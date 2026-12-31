// SPDX-License-Identifier: MIT
#include "vulkan/driver/driver.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cstring>

namespace arcturus::engine::vulkan {

namespace {
constexpr uint64_t kPage = 65536;
// How much a heap that has COUNT pieces asks for next: a program that draws a button has no use for what the window server has
uint64_t pieceAfter(size_t count) { return (4ull << 20) << std::min<size_t>(count, 3); }
constexpr uint64_t roundUp(uint64_t v, uint64_t to) { return (v + to - 1) / to * to; }
}  // namespace

// --- room ------------------------------------------------------------------------------------------------------------------------------

Heap::Room Heap::take(uint64_t bytes, uint64_t align) {
    for (uint32_t n = 0; n < pieces_.size(); n++) {
        Piece& p = pieces_[n];
        for (auto it = p.free.begin(); it != p.free.end(); ++it) {
            const uint64_t from = it->first, room = it->second, at = roundUp(from, align);
            if (at - from > room || bytes > room - (at - from)) continue;
            p.free.erase(it);
            if (at != from) p.free[from] = at - from;
            if (at + bytes != from + room) p.free[at + bytes] = from + room - at - bytes;
            return Room{n, at, bytes};
        }
    }
    return {};
}
void Heap::give(const Room& r) {
    if (!r) return;
    std::map<uint64_t, uint64_t>& free = pieces_[r.piece].free;
    auto it = free.emplace(r.at, r.bytes).first;
    const auto next = std::next(it);
    if (next != free.end() && it->first + it->second == next->first) it->second += next->second, free.erase(next);
    if (it == free.begin()) return;
    const auto before = std::prev(it);
    if (before->first + before->second == it->first) before->second += it->second, free.erase(it);
}
uint32_t Heap::add(Piece p) {
    p.free[0] = p.bytes;
    for (uint32_t n = 0; n < pieces_.size(); n++) {
        if (pieces_[n].memory == VK_NULL_HANDLE) return pieces_[n] = std::move(p), n;
    }
    pieces_.push_back(std::move(p));
    return uint32_t(pieces_.size() - 1);
}

VkResult Driver::bufferOver(uint64_t bytes, bool given, VkBuffer* out) {
    VkExternalMemoryBufferCreateInfo e{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    e.handleTypes = given_.hardwareBuffer != nullptr ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID : VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, given ? &e : nullptr};
    b.size = bytes;
    b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
              VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    return f_.CreateBuffer(device_, &b, nullptr, out);
}

uint32_t Driver::typeOf(uint32_t types, bool shared) const {
    // both sides see it: rather as the processor's caches do, for what the GPU writes is read here; an image is the GPU's alone
    const VkMemoryPropertyFlags must = shared ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
    const VkMemoryPropertyFlags likes = shared ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t type = ~0u;
    for (uint32_t n = 0; n < memories_.memoryTypeCount; n++) {
        const VkMemoryPropertyFlags has = memories_.memoryTypes[n].propertyFlags;
        if ((types >> n & 1) == 0 || (has & must) != must || (has & (VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) != 0) continue;
        if ((has & likes) == likes) return n;
        if (type == ~0u) type = n;
    }
    return type;
}

// The whole of what was given as the driver's memory; its buffers come one by one (adopt)
bool Driver::takeGiven(PFN_vkGetInstanceProcAddr get, std::string* why) {
    auto bad = [&](const std::string& what) { return *why = name_ + ": " + what, false; };
    const bool android = given_.hardwareBuffer != nullptr;
    const auto handle = android ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID : VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    // (the one thing asked of a driver that wants a buffer to have its memory alone is that it is not such a driver)
    if (auto ask = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(get(instance_, "vkGetPhysicalDeviceExternalBufferProperties"))) {
        VkPhysicalDeviceExternalBufferInfo i{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        i.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, i.handleType = handle;
        VkExternalBufferProperties p{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        ask(gpu_, &i, &p);
        const VkExternalMemoryFeatureFlags can = p.externalMemoryProperties.externalMemoryFeatures;
        if ((can & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0) return bad("a buffer over memory it is given is not to be had");
        if (can & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) return bad("one buffer alone over memory it is given");
    }
    VkBuffer probe = VK_NULL_HANDLE;
    if (const VkResult r = bufferOver(kPage, true, &probe)) return bad(std::string("a buffer over memory it is given: ") + nameOf(r));
    VkMemoryRequirements needs;
    f_.GetBufferMemoryRequirements(device_, probe, &needs);
    f_.DestroyBuffer(device_, probe, nullptr);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    a.allocationSize = given_.bytes;
    VkImportMemoryHostPointerInfoEXT pointer{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    ImportHardwareBuffer buffer{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, nullptr, given_.hardwareBuffer};
    uint32_t types = 0;
    VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
    if (android) {
        const auto ask = reinterpret_cast<GetHardwareBufferProperties>(f_.GetDeviceProcAddr(device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
        HardwareBufferProperties p{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, nullptr, 0, 0};
        if (ask != nullptr) r = ask(device_, given_.hardwareBuffer, &p);
        types = p.memoryTypeBits, a.allocationSize = p.allocationSize, a.pNext = &buffer;
        if (r == VK_SUCCESS && p.allocationSize < given_.bytes) return bad("a hardware buffer smaller than it was made");
    } else {
        const auto ask = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(f_.GetDeviceProcAddr(device_, "vkGetMemoryHostPointerPropertiesEXT"));
        VkMemoryHostPointerPropertiesEXT p{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        if (ask != nullptr) r = ask(device_, handle, given_.at, &p);
        types = p.memoryTypeBits, a.pNext = &pointer;
        pointer.handleType = handle, pointer.pHostPointer = given_.at;
    }
    if (r != VK_SUCCESS) return bad(std::string("memory it is given: ") + nameOf(r));
    // (a hardware buffer's type may say nothing of the processor's side of it, which is not the driver's: whether the two see
    // each other's writes is tried, serve.hpp's regionWorks)
    types &= needs.memoryTypeBits;
    a.memoryTypeIndex = typeOf(types, true);
    if (a.memoryTypeIndex == ~0u) a.memoryTypeIndex = typeOf(types, false);
    if (a.memoryTypeIndex == ~0u) return bad("no type of memory for what it is given");
    givenType_ = a.memoryTypeIndex;
    if ((r = f_.AllocateMemory(device_, &a, nullptr, &givenMemory_))) return bad(std::string("memory it is given: ") + nameOf(r));
    return true;
}

uint32_t Driver::adopt(uint64_t at, uint64_t bytes) {
    std::lock_guard<std::mutex> g(lock_);
    if (givenMemory_ == VK_NULL_HANDLE || bytes == 0 || at % kPage != 0 || at > given_.bytes || bytes > given_.bytes - at) return 0;
    Memory m;
    m.at = given_.at + at, m.bytes = bytes;
    if (bufferOver(bytes, true, &m.alone) != VK_SUCCESS) return 0;
    VkMemoryRequirements needs;
    f_.GetBufferMemoryRequirements(device_, m.alone, &needs);
    if ((needs.memoryTypeBits >> givenType_ & 1) == 0 || at % needs.alignment != 0 || needs.size > roundUp(bytes, kPage) ||
        f_.BindBufferMemory(device_, m.alone, givenMemory_, at) != VK_SUCCESS) {
        f_.DestroyBuffer(device_, m.alone, nullptr);
        return 0;
    }
    memory_[nextMemory_] = m;
    return nextMemory_++;
}

bool Driver::addPiece(Heap* heap, uint64_t bytes, uint32_t types, bool buffers, std::string* why) {
    auto bad = [&](const char* what, VkResult r) {
        *why = std::string(what) + ": " + nameOf(r);
        return false;
    };
    Heap::Piece p;
    p.bytes = bytes;
    if (buffers) {
        if (const VkResult r = bufferOver(bytes, false, &p.buffer)) return bad("a buffer", r);
        VkMemoryRequirements needs;
        f_.GetBufferMemoryRequirements(device_, p.buffer, &needs);
        types = needs.memoryTypeBits, bytes = needs.size;
    }
    const uint32_t type = typeOf(types, buffers);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    a.allocationSize = bytes, a.memoryTypeIndex = type;
    VkResult r = type == ~0u ? VK_ERROR_OUT_OF_DEVICE_MEMORY : f_.AllocateMemory(device_, &a, nullptr, &p.memory);
    if (r == VK_SUCCESS && buffers) {
        r = f_.BindBufferMemory(device_, p.buffer, p.memory, 0);
        void* at = nullptr;
        if (r == VK_SUCCESS) r = f_.MapMemory(device_, p.memory, 0, VK_WHOLE_SIZE, 0, &at);
        p.at = static_cast<uint8_t*>(at);
    }
    if (r != VK_SUCCESS) {
        if (p.buffer != VK_NULL_HANDLE) f_.DestroyBuffer(device_, p.buffer, nullptr);
        if (p.memory != VK_NULL_HANDLE) f_.FreeMemory(device_, p.memory, nullptr);
        return bad("memory", r);
    }
    heap->add(std::move(p));
    return true;
}

bool Driver::room(uint64_t bytes, Heap::Room* out) {
    bytes = roundUp(std::max<uint64_t>(bytes, 1), kPage);
    if ((*out = shared_.take(bytes, kPage))) return true;
    std::string why;
    const uint64_t want = pieceAfter(shared_.pieces().size());
    if (!addPiece(&shared_, std::max(bytes, want), ~0u, true, &why) &&
        !(want > bytes && addPiece(&shared_, bytes, ~0u, true, &why))) {
        return failed(why);
    }
    return bool(*out = shared_.take(bytes, kPage));
}
constexpr uint64_t kMostMemory = 1ull << 40;
void* Driver::allocate(uint64_t bytes, uint32_t* memory) {
    std::lock_guard<std::mutex> g(lock_);
    Heap::Room r;
    if (bytes > kMostMemory || !room(bytes, &r)) return why_.clear(), nullptr;
    *memory = nextMemory_++;
    memory_[*memory].room = r;
    uint8_t* at = shared_[r.piece].at + r.at;
    memset(at, 0, size_t(r.bytes));
    return at;
}
void Driver::release(uint32_t memory) {
    std::lock_guard<std::mutex> g(lock_);
    const auto it = memory_.find(memory);
    if (it == memory_.end() || it->second.own) return;
    if (it->second.alone != VK_NULL_HANDLE) f_.DestroyBuffer(device_, it->second.alone, nullptr);
    else shared_.give(it->second.room);
    memory_.erase(it);
}

// --- images --------------------------------------------------------------------------------------------------------------------------------

// whether the GPU does with the format what USAGE says, and in *NO what it does not
bool Driver::does(const Format& f, uint32_t usage, VkFormatFeatureFlags* no) {
    VkFormatProperties has;
    f_.GetPhysicalDeviceFormatProperties(gpu_, f.vk, &has);
    const VkFormatFeatureFlags target = f.aspects == VK_IMAGE_ASPECT_COLOR_BIT ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    const VkFormatFeatureFlags lacks = ((usage & kUsedSampled ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT : 0) | (usage & kUsedStorage ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : 0) |
                                        (usage & kUsedTarget ? target : 0)) & ~has.optimalTilingFeatures;
    if (no != nullptr) *no = lacks;
    return lacks == 0;
}

bool Driver::addImage(const ImageRecord& r) {
    Image i;
    i.is = r;
    i.format = formatOf(r.format);
    if (i.format.vk == VK_FORMAT_UNDEFINED) return failed("an image of pixel format " + std::to_string(r.format) + ", which Vulkan has not");
    const bool deep = r.type == 7, flat = r.type <= 1, cube = r.type == 5 || r.type == 6;
    const uint32_t most = deep ? limits_.maxImageDimension3D : cube ? limits_.maxImageDimensionCube : flat ? limits_.maxImageDimension1D : limits_.maxImageDimension2D;
    if (r.type > 7 || r.width == 0 || r.height == 0 || r.depth == 0 || r.levels == 0 || r.levels > 16 || r.layers == 0 || r.layers > limits_.maxImageArrayLayers ||
        std::max({r.width, r.height, r.depth}) > most || (r.samples & (r.samples - 1)) != 0 || r.samples == 0 || r.samples > 8 || 
        (cube && (r.layers % 6 != 0 || r.width != r.height)) || (flat && r.height != 1) || (!deep && r.depth != 1) || (deep && r.layers != 1) || (r.samples != 1) != (r.type == 4 || r.type == 8) ||
        (r.samples != 1 && (r.levels != 1 || (caps_.samples & r.samples) == 0)) || (std::max({r.width, r.height, r.depth}) >> (r.levels - 1)) == 0) {
        return failed("an image of " + std::to_string(r.width) + " x " + std::to_string(r.height) + " x " + std::to_string(r.depth) + ", " + std::to_string(r.layers) +
                      " layers, " + std::to_string(r.levels) + " levels, " + std::to_string(r.samples) + " samples");
    }
    VkImageCreateInfo c{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    const bool color = i.format.aspects == VK_IMAGE_ASPECT_COLOR_BIT, target = (r.usage & kUsedTarget) != 0;
    c.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (r.usage & kUsedSampled) c.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (r.usage & kUsedStorage) c.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (target) c.usage |= color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (r.usage & kUsedInput) c.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if ((r.usage & kUsedInput) != 0 && !target) return failed("an image read back that is not drawn into");
    VkFormatFeatureFlags no = 0;
    does(i.format, r.usage, &no);
    if (color && no == VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT && i.format.blockW == 1) {
        // (a view in another format may be stored into; whether one is, is seen when it is made)
        no = 0, c.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }
    if (no != 0) {
        return failed("a texture of pixel format " + std::to_string(r.format) + " " +
                      (no & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT ? "sampled" : no & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ? "stored into" : "drawn into") + ", which this GPU does not do");
    }
    // views of it in other formats cost it the GPU's compression, so the driver is told of the one pair there is where it can be
    // (and where the GPU has it: R8 in sRGB is not everywhere, and R8 without is)
    Format pair = i.format;
    pair.vk = pair.pair;
    if (pair.vk != VK_FORMAT_UNDEFINED && !does(pair, kUsedSampled, nullptr)) i.format.pair = VK_FORMAT_UNDEFINED;
    const VkFormat both[2] = {i.format.vk, i.format.pair};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    list.viewFormatCount = 2, list.pViewFormats = both;
    if (r.usage & kUsedAnew) c.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    else if (i.format.pair != VK_FORMAT_UNDEFINED) {
        c.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (namesFormats_) c.pNext = &list;
    }
    if (cube) c.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (deep && target) c.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    c.imageType = deep ? VK_IMAGE_TYPE_3D : flat ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    c.format = i.format.vk;
    c.extent = {r.width, r.height, r.depth};
    c.mipLevels = r.levels, c.arrayLayers = r.layers;
    c.samples = VkSampleCountFlagBits(r.samples);
    c.tiling = VK_IMAGE_TILING_OPTIMAL;
    VkImageFormatProperties within{};
    const VkResult served = f_.GetPhysicalDeviceImageFormatProperties(gpu_, c.format, c.imageType, c.tiling, c.usage, c.flags, &within);
    if (served != VK_SUCCESS || r.width > within.maxExtent.width || r.height > within.maxExtent.height || r.depth > within.maxExtent.depth || r.levels > within.maxMipLevels ||
        r.layers > within.maxArrayLayers || (within.sampleCounts & r.samples) == 0) {
        return failed("a texture of pixel format " + std::to_string(r.format) + ", " + std::to_string(r.layers) + " layers and " + std::to_string(r.samples) + " samples, which this GPU does not do");
    }
    if (const VkResult e = f_.CreateImage(device_, &c, nullptr, &i.image)) return failed("an image", e);
    VkMemoryRequirements needs;
    f_.GetImageMemoryRequirements(device_, i.image, &needs);
    i.heap = uint32_t(__builtin_ctz(needs.memoryTypeBits | 0x80000000u));
    Heap& heap = images_[i.heap];
    const uint64_t align = std::max<uint64_t>(needs.alignment, 4096), bytes = roundUp(needs.size, 4096);
    std::string why;
    const uint64_t want = pieceAfter(heap.pieces().size());
    if (!(i.room = heap.take(bytes, align)) &&
        ((!addPiece(&heap, std::max(bytes, want), needs.memoryTypeBits, false, &why) &&
          !(want > bytes && addPiece(&heap, bytes, needs.memoryTypeBits, false, &why))) ||
         !(i.room = heap.take(bytes, align)))) {
        f_.DestroyImage(device_, i.image, nullptr);
        return failed("an image's " + why);
    }
    if (const VkResult e = f_.BindImageMemory(device_, i.image, heap[i.room.piece].memory, i.room.at)) {
        f_.DestroyImage(device_, i.image, nullptr);
        heap.give(i.room);
        return failed("an image's memory", e);
    }
    i.parts.resize(size_t(r.levels) * r.layers);
    const auto old = imageOf_.find(r.id);
    if (old == imageOf_.end()) {
        imageOf_.emplace(r.id, std::move(i));
        return true;
    }
    // made again, with what it held and the views of it, which work recorded before this may name
    Image was = std::move(old->second);
    old->second = std::move(i);
    Image& now = old->second;
    const bool alike = was.is.type == r.type && was.is.format == r.format && was.is.width == r.width && was.is.height == r.height && was.is.depth == r.depth &&
                       was.is.levels == r.levels && was.is.layers == r.layers && was.is.samples == r.samples;
    if (!alike) {
        dropImage(was);
        return failed("an image made again as another");
    }
    use(was, 0, r.levels, 0, r.layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    use(now, 0, r.levels, 0, r.layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    for (uint32_t l = 0; l < r.levels; l++) {
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {now.format.aspects, l, 0, r.layers};
        copy.extent = {std::max(1u, r.width >> l), std::max(1u, r.height >> l), std::max(1u, r.depth >> l)};
        f_.CmdCopyImage(cb_, was.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, now.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    std::vector<ViewRecord> views;
    for (const uint32_t v : was.views) views.push_back(viewOf_[v].is);
    dropImage(was);
    bool ok = true;
    for (const ViewRecord& v : views) ok = addView(v) && ok;
    return ok;
}

// (it may still be in use by what was recorded: it goes when that is done)
void Driver::dropImage(Image& i) {
    for (const uint32_t v : i.views) {
        const auto it = viewOf_.find(v);
        if (it == viewOf_.end()) continue;
        goneViews_.push_back(it->second.view);
        viewOf_.erase(it);
        for (size_t n = 0; n < frames_.size();) {
            if (std::find(std::begin(frames_[n].views), std::end(frames_[n].views), v) == std::end(frames_[n].views)) {
                n++;
                continue;
            }
            goneFrames_.push_back(frames_[n].frame);
            frames_[n] = frames_.back();
            frames_.pop_back();
        }
    }
    i.views.clear();
    goneImages_.push_back(std::move(i));
}

bool Driver::addView(const ViewRecord& r) {
    Image* i = find(imageOf_, r.image, "an image");
    if (i == nullptr || viewOf_.count(r.id) != 0 || (r.usage & 15) == 0) return failed("a view of no image, of no use, or one there is already");
    View v;
    v.is = r;
    v.format = formatOf(r.format);
    const bool deep = i->is.type == 7;
    const uint32_t layers = deep && r.type != 7 ? std::max(1u, i->is.depth >> r.level) : i->is.layers;
    if (v.format.vk == VK_FORMAT_UNDEFINED || r.type > 7 || r.levels == 0 || r.layers == 0 || r.level >= i->is.levels || r.levels > i->is.levels - r.level ||
        (r.type != 7 && (r.layer >= layers || r.layers > layers - r.layer))) {
        return failed("a view outside its image");
    }
    // (what it is of decides what it may be, in which formats and for what use)
    auto shape = [](uint32_t type) { return type <= 1 ? 1 : type == 7 ? 3 : type == 4 ? 4 : 2; };
    const Format& f = i->format;
    const bool sliced = deep && (r.type == 2 || r.type == 3) && (i->is.usage & r.usage & kUsedTarget) != 0;
    const bool cubes = r.type == 5 || r.type == 6;
    if ((shape(r.type) != shape(i->is.type) && !sliced) || (cubes && ((i->is.type != 5 && i->is.type != 6) || r.layers < 6 || (r.type == 6 && r.layers % 6 != 0)))) {
        return failed("a view of type " + std::to_string(r.type) + " of an image of type " + std::to_string(i->is.type));
    }
    if ((r.usage & (kUsedSampled | kUsedStorage | kUsedTarget | kUsedInput) & ~i->is.usage) != 0) return failed("a view of more use than its image");
    const bool cast = (i->is.usage & kUsedAnew) != 0 && f.aspects == VK_IMAGE_ASPECT_COLOR_BIT && v.format.aspects == f.aspects && v.format.bytes == f.bytes &&
                      v.format.blockW == f.blockW && v.format.blockH == f.blockH;
    if (v.format.vk != f.vk && v.format.vk != f.pair && !cast) return failed("a view of an image's pixels as others");
    if (!does(v.format, r.usage)) return failed("a view in pixel format " + std::to_string(r.format) + ", which this GPU does not use so");
    static const VkImageViewType kTypes[] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                             VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_VIEW_TYPE_3D};
    VkImageViewCreateInfo c{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    const bool color = v.format.aspects == VK_IMAGE_ASPECT_COLOR_BIT, target = (r.usage & kUsedTarget) != 0;
    usage.usage = (r.usage & kUsedSampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) | (r.usage & kUsedStorage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) |
                  (r.usage & kUsedInput ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0) |
                  (target ? color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0);
    c.pNext = &usage;
    c.image = i->image;
    c.viewType = kTypes[r.type];
    // (a cube's faces and a volume's planes are stored into one by one)
    if ((r.usage & kUsedStorage) && (r.type == 5 || r.type == 6)) c.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    c.format = v.format.vk;
    v.aspect = v.format.aspects;
    if (!target && (v.aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) v.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    const uint32_t layerCount = r.type == 7 ? 1 : r.type == 5 ? std::min(r.layers, 6u) : r.type == 0 || r.type == 2 || r.type == 4 ? 1 : r.layers;
    c.subresourceRange = {v.aspect, r.level, r.levels, r.type == 7 ? 0 : r.layer, layerCount};
    v.is.layer = c.subresourceRange.baseArrayLayer, v.is.layers = layerCount;
    if ((r.usage & (kUsedTarget | kUsedStorage | kUsedInput)) == 0) {
        VkComponentSwizzle to[4];
        for (uint32_t k = 0; k < 4; k++) {
            const uint8_t s = r.swizzle[k];
            if (s > 5) return failed("a swizzle past alpha");
            to[k] = v.format.alpha && s >= 2 ? s == 5 ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ZERO : VkComponentSwizzle(VK_COMPONENT_SWIZZLE_ZERO + s);
        }
        c.components = {to[0], to[1], to[2], to[3]};
    }
    if (const VkResult e = f_.CreateImageView(device_, &c, nullptr, &v.view)) return failed("a view", e);
    i->views.push_back(r.id);
    viewOf_.emplace(r.id, v);
    return true;
}

bool Driver::addSampler(const SamplerRecord& r) {
    if (samplerOf_.count(r.id) != 0 || r.minFilter > 1 || r.magFilter > 1 || r.mipFilter > 2 || r.compare > 7 || r.border > 2 || !(r.lodMin >= 0) || !(r.lodMax >= 0)) return failed("a sampler that is none");
    auto address = [&](uint32_t a) {
        switch (a) {
        case 1: return mirrorsOnce_ ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 4: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    const bool zero = r.sAddress == 4 || r.tAddress == 4 || r.rAddress == 4;
    VkSamplerCreateInfo c{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    c.minFilter = VkFilter(r.minFilter), c.magFilter = VkFilter(r.magFilter);
    c.mipmapMode = r.mipFilter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    c.addressModeU = address(r.sAddress), c.addressModeV = address(r.tAddress), c.addressModeW = address(r.rAddress);
    c.anisotropyEnable = r.anisotropy > 1 && (caps_.features & kAnisotropy) != 0;
    c.maxAnisotropy = std::min(float(std::max(1u, r.anisotropy)), limits_.maxSamplerAnisotropy);
    c.compareEnable = r.compare != 0, c.compareOp = VkCompareOp(r.compare);
    // (without mip levels the first is the one: a quarter keeps the other filter for what is made smaller, as the
    // specification's own note on this has it)
    c.minLod = r.mipFilter == 0 ? 0 : r.lodMin, c.maxLod = r.mipFilter == 0 ? 0.25f : std::max(r.lodMin, r.lodMax);
    static const VkBorderColor kBorders[] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE};
    c.borderColor = zero ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : kBorders[r.border];
    VkSampler s;
    if (const VkResult e = f_.CreateSampler(device_, &c, nullptr, &s)) return failed("a sampler", e);
    samplerOf_[r.id] = s;
    return true;
}

// --- shaders and pipelines --------------------------------------------------------------------------------------------------------------------

bool Driver::addShader(const ShaderRecord& r, const uint32_t* words) {
    if (shaderOf_.count(r.id) != 0 || r.stage > kKernel || r.words < 5) return failed("a shader that is none");
    Shader s;
    s.stage = ShaderStage(r.stage);
    static_assert(sizeof s.uses == sizeof r.uses);
    memcpy(&s.uses, r.uses, sizeof s.uses);
    if ((s.uses.uniform & s.uses.constant) != 0 || (s.stage != kFragment && s.uses.inputs != 0)) return failed("a shader that uses one thing as two");
    if ((s.uses.needs & ~caps_.has) != 0) return failed("a shader that needs what this GPU has not: " + std::to_string(s.uses.needs & ~caps_.has));
    VkShaderModuleCreateInfo c{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    c.codeSize = 4 * size_t(r.words), c.pCode = words;
    if (const VkResult e = f_.CreateShaderModule(device_, &c, nullptr, &s.module)) return failed("a shader", e);
    const VkShaderStageFlags stage = s.stage == kVertex ? VK_SHADER_STAGE_VERTEX_BIT : s.stage == kFragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
    std::vector<VkDescriptorSetLayoutBinding> in[2];
    auto add = [&](uint32_t set, uint32_t bits, uint32_t from, Bound kind) {
        for (; bits != 0; bits &= bits - 1) {
            const uint32_t binding = from + uint32_t(__builtin_ctz(bits));
            in[set].push_back({binding, descriptorOf(kind), 1, stage, nullptr});
            s.sets[set].kinds[binding] = uint8_t(uint32_t(kind) + 1);
        }
    };
    add(0, s.uses.uniform, 0, Bound::kUniform);
    add(0, s.uses.constant, 0, Bound::kStorage);
    add(0, s.uses.device, kDeviceBuffers, Bound::kStorage);
    add(1, s.uses.sampled, 0, Bound::kTexture);
    add(1, s.uses.images, kStorageImages, Bound::kImage);
    add(1, s.uses.samplers, kSamplers, Bound::kSampler);
    add(1, s.uses.inputs, kInputAttachments, Bound::kInput);
    bool ok = true;
    for (uint32_t n = 0; n < 2; n++) {
        VkDescriptorSetLayoutCreateInfo l{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        l.bindingCount = s.sets[n].bindings = uint32_t(in[n].size()), l.pBindings = in[n].data();
        ok &= failed("a set's layout", f_.CreateDescriptorSetLayout(device_, &l, nullptr, &s.sets[n].layout));
    }
    shaderOf_.emplace(r.id, s);
    return ok;
}

bool Driver::layoutOf(const Shader* first, const Shader* second, Pipeline* p) {
    VkDescriptorSetLayout sets[4];
    uint32_t n = 0;
    uint32_t uniform = 0, storage = 0;
    // (the same for every draw's pipeline: what is bound for one stays for the next)
    const VkPushConstantRange push{first->stage == kKernel ? VkShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT) : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
    for (const Shader* s : {first, second}) {
        if (s == nullptr) continue;
        for (const SetLayout& l : s->sets) p->sets[n] = l, sets[n++] = l.layout;
        uniform = std::max(uniform, uint32_t(__builtin_popcount(s->uses.uniform)));
        storage = std::max(storage, uint32_t(__builtin_popcount(s->uses.constant) + __builtin_popcount(s->uses.device)));
        const uint32_t images = uint32_t(__builtin_popcount(s->uses.sampled)), stored = uint32_t(__builtin_popcount(s->uses.images));
        if (images > limits_.maxPerStageDescriptorSampledImages || stored > limits_.maxPerStageDescriptorStorageImages) {
            return failed("a stage of " + std::to_string(images) + " textures and " + std::to_string(stored) + " it stores into: more than this GPU binds");
        }
    }
    if (uniform > limits_.maxPerStageDescriptorUniformBuffers || storage > limits_.maxPerStageDescriptorStorageBuffers) {
        return failed("a stage of " + std::to_string(uniform) + " uniform and " + std::to_string(storage) + " storage buffers: more than this GPU binds");
    }
    VkPipelineLayoutCreateInfo c{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    c.setLayoutCount = n, c.pSetLayouts = sets;
    c.pushConstantRangeCount = 1, c.pPushConstantRanges = &push;
    return failed("a pipeline's layout", f_.CreatePipelineLayout(device_, &c, nullptr, &p->layout));
}

// whether each number of a pipeline's is one, and one this GPU does
bool Driver::sound(const PipelineState& s) const {
    const uint32_t has = caps_.features;
    bool ok = s.primitive <= 4 && s.cull <= 2 && s.winding <= 1 && s.depthCompare <= 7 && s.samples <= 8 && (caps_.samples & s.samples) != 0 && (s.samples & (s.samples - 1)) == 0;
    ok = ok && (s.depthClamp == 0 || has & kDepthClamp) && (s.outlined == 0 || has & kOutlines) && (s.alphaToOne == 0 || has & kAlphaToOne);
    for (const StencilRecord* t : {&s.front, &s.back}) ok = ok && std::max({t->compare, t->stencilFail, t->depthFail, t->pass}) <= 7;
    for (const BlendRecord& b : s.blend) {
        ok = ok && std::max(b.rgbOp, b.alphaOp) <= 4;
        for (const uint32_t f : {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha}) ok = ok && f <= 18 && (f < 15 || caps_.has & kNeedsDualSource);
    }
    for (const AttributeRecord& a : s.attributes) ok = ok && (a.format == 0 || (a.buffer < 31 && a.offset <= limits_.maxVertexInputAttributeOffset));
    for (const LayoutRecord& l : s.layouts) ok = ok && l.stride <= limits_.maxVertexInputBindingStride && l.step <= 4 && (l.step != 2 || l.rate == 1 || has & kInstanceRates);
    return ok;
}

bool Driver::addPipeline(const PipelineRecord& r) {
    const Shader* vs = find(shaderOf_, r.state.vertex, "a shader");
    const Shader* fs = r.state.fragment != 0 ? find(shaderOf_, r.state.fragment, "a shader") : nullptr;
    if (pipelineOf_.count(r.id) != 0 || vs == nullptr || vs->stage != kVertex || (r.state.fragment != 0 && (fs == nullptr || fs->stage != kFragment))) {
        return failed("a pipeline of no such shaders");
    }
    uint32_t described = 0;
    for (uint32_t a = 0; a < 31; a++) described |= uint32_t(r.state.attributes[a].format != 0) << a;
    if ((vs->uses.attributes & ~described) != 0) return failed("a vertex shader that reads what nothing describes");
    if (!sound(r.state)) return failed("a pipeline this GPU has no such state for");
    Pipeline p;
    p.state = r.state;
    const bool ok = layoutOf(vs, fs, &p);
    pipelineOf_.emplace(r.id, std::move(p));
    return ok;
}

namespace {
struct Subgroup {
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo size{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, nullptr, 0};
};
}  // namespace

bool Driver::addKernel(const KernelRecord& r) {
    const Shader* s = find(shaderOf_, r.shader, "a shader");
    if (pipelineOf_.count(r.id) != 0 || s == nullptr || s->stage != kKernel) return failed("a kernel's pipeline of no such shader");
    Pipeline p;
    p.kernel = true, p.compute = r;
    bool ok = layoutOf(s, nullptr, &p);
    uint64_t threads = 1;
    for (uint32_t i = 0; i < 3; i++) threads = r.local[i] <= limits_.maxComputeWorkGroupSize[i] ? threads * r.local[i] : 0;
    if (threads == 0 || threads > limits_.maxComputeWorkGroupInvocations) ok = failed("a threadgroup of " + std::to_string(threads) + " threads");
    if (ok) {
        const VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
        const VkSpecializationInfo local{3, entries, sizeof r.local, r.local};
        Subgroup subgroup;
        subgroup.size.requiredSubgroupSize = lanesAsked_;
        VkComputePipelineCreateInfo c{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        c.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        if (lanesAsked_ != 0 && (s->uses.needs & kNeedsGroupOperations) != 0) c.stage.pNext = &subgroup.size;
        c.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT, c.stage.module = s->module, c.stage.pName = "main", c.stage.pSpecializationInfo = &local;
        c.layout = p.layout;
        ok = failed("a kernel's pipeline", f_.CreateComputePipelines(device_, cache_, 1, &c, nullptr, &p.whole));
        unshared_++, madeLast_ = std::chrono::steady_clock::now();
    }
    pipelineOf_.emplace(r.id, std::move(p));
    return ok;
}

VkRenderPass Driver::passFor(const PassKind& kind) {
    for (const auto& [k, pass] : passes_) {
        if (k == kind) return pass;
    }
    const TargetKind& t = kind.targets;
    static const VkAttachmentLoadOp kLoads[] = {VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_CLEAR};
    auto stores = [](uint8_t s) { return s ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE; };
    std::vector<VkAttachmentDescription> all;
    VkAttachmentReference color[8], resolve[8], input[8], depth{VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
    uint32_t colors = 0;
    for (uint32_t i = 0; i < 8; i++) {
        color[i] = resolve[i] = input[i] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
        if (t.color[i] == VK_FORMAT_UNDEFINED) continue;
        colors = i + 1;
        const VkImageLayout layout = kind.general >> i & 1 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color[i] = {uint32_t(all.size()), layout};
        if (t.inputs >> i & 1) input[i] = color[i];
        all.push_back({0, t.color[i], VkSampleCountFlagBits(t.samples), kLoads[kind.load[i]], stores(kind.store[i]), VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                       VK_ATTACHMENT_STORE_OP_DONT_CARE, layout, layout});
    }
    for (uint32_t i = 0; i < 8; i++) {
        if ((kind.resolves >> i & 1) == 0) continue;
        resolve[i] = {uint32_t(all.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        all.push_back({0, t.color[i], VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                       VK_ATTACHMENT_STORE_OP_DONT_CARE, resolve[i].layout, resolve[i].layout});
    }
    if (t.depth != VK_FORMAT_UNDEFINED) {
        const VkImageLayout layout = kind.general & 256 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth = {uint32_t(all.size()), layout};
        all.push_back({0, t.depth, VkSampleCountFlagBits(t.samples), kLoads[kind.load[8]], stores(kind.store[8]), kLoads[kind.load[9]], stores(kind.store[9]), layout, layout});
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = colors, sub.pColorAttachments = color;
    if (kind.resolves != 0) sub.pResolveAttachments = resolve;
    if (t.inputs != 0) sub.inputAttachmentCount = colors, sub.pInputAttachments = input;
    sub.pDepthStencilAttachment = &depth;
    // (a draw that reads what the draws before it left there waits for them, pixel by pixel)
    const VkSubpassDependency self{0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                   VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT};
    VkRenderPassCreateInfo c{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    c.attachmentCount = uint32_t(all.size()), c.pAttachments = all.data();
    c.subpassCount = 1, c.pSubpasses = &sub;
    if (t.inputs != 0) c.dependencyCount = 1, c.pDependencies = &self;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (!failed("a render pass", f_.CreateRenderPass(device_, &c, nullptr, &pass))) return VK_NULL_HANDLE;
    passes_.emplace_back(kind, pass);
    return pass;
}

VkFramebuffer Driver::frameFor(VkRenderPass pass, const uint32_t (&views)[17], uint32_t count, uint32_t w, uint32_t h) {
    for (const Frame& f : frames_) {
        if (f.pass == pass && f.width == w && f.height == h && memcmp(f.views, views, sizeof f.views) == 0) return f.frame;
    }
    Frame f{pass, {}, w, h, VK_NULL_HANDLE};
    VkImageView of[17];
    for (uint32_t i = 0; i < 17; i++) f.views[i] = views[i];
    for (uint32_t i = 0; i < count; i++) of[i] = viewOf_[views[i]].view;
    VkFramebufferCreateInfo c{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    c.renderPass = pass, c.attachmentCount = count, c.pAttachments = of;
    c.width = w, c.height = h, c.layers = 1;
    if (!failed("a framebuffer", f_.CreateFramebuffer(device_, &c, nullptr, &f.frame))) return VK_NULL_HANDLE;
    constexpr size_t kMost = 128;
    if (frames_.size() == kMost) {
        goneFrames_.push_back(frames_.front().frame);
        frames_.erase(frames_.begin());
    }
    frames_.push_back(f);
    return f.frame;
}

namespace {
VkStencilOpState stencilOf(const StencilRecord& s) {
    return {VkStencilOp(s.stencilFail & 7), VkStencilOp(s.pass & 7), VkStencilOp(s.depthFail & 7), VkCompareOp(s.compare & 7), s.readMask, s.writeMask, 0};
}
// An alpha alone lies in the red here, so the colour's equation is the alpha's, and the alpha there is is the colour there is
VkBlendFactor alphaFactorOf(uint32_t f) {
    switch (blendFactorOf(f)) {
    case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ONE;
    case VK_BLEND_FACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case VK_BLEND_FACTOR_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default: return blendFactorOf(f);
    }
}
VkPipelineColorBlendAttachmentState blendOf(const BlendRecord& b, bool alpha) {
    VkPipelineColorBlendAttachmentState o{};
    o.blendEnable = b.enabled != 0;
    o.srcColorBlendFactor = alpha ? alphaFactorOf(b.srcAlpha) : blendFactorOf(b.srcRgb), o.dstColorBlendFactor = alpha ? alphaFactorOf(b.dstAlpha) : blendFactorOf(b.dstRgb);
    o.colorBlendOp = VkBlendOp(std::min(alpha ? b.alphaOp : b.rgbOp, 4u));
    o.srcAlphaBlendFactor = blendFactorOf(b.srcAlpha), o.dstAlphaBlendFactor = blendFactorOf(b.dstAlpha), o.alphaBlendOp = VkBlendOp(std::min(b.alphaOp, 4u));
    // (Metal counts red 8, green 4, blue 2, alpha 1)
    if (alpha) o.colorWriteMask = b.writeMask & 1 ? VK_COLOR_COMPONENT_R_BIT : 0;
    else for (uint32_t c = 0; c < 4; c++) o.colorWriteMask |= b.writeMask & (8u >> c) ? 1u << c : 0;
    return o;
}
}  // namespace

VkPipeline Driver::pipelineFor(Pipeline& p, const TargetKind& kind, VkRenderPass pass) {
    uint32_t n = 0;
    while (n < kinds_.size() && !(kinds_[n] == kind)) n++;
    if (n == kinds_.size()) kinds_.push_back(kind);
    for (const auto& [of, pipeline] : p.forTargets) {
        if (of == n) return pipeline;
    }
    const PipelineState& s = p.state;
    const Shader& vs = shaderOf_[s.vertex];
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].module = vs.module, stages[0].pName = "main";
    if (s.fragment != 0) stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].module = shaderOf_[s.fragment].module, stages[1].pName = "main";

    VkVertexInputAttributeDescription attributes[31];
    VkVertexInputBindingDescription bindings[31];
    VkVertexInputBindingDivisorDescriptionEXT divisors[31];
    uint32_t attributeCount = 0, bindingCount = 0, divisorCount = 0, used = 0;
    for (uint32_t a = 0; a < 31; a++) {
        const AttributeRecord& r = s.attributes[a];
        if (r.format == 0) continue;
        const VkFormat f = vertexFormatOf(r.format);
        VkFormatProperties has{};
        if (f != VK_FORMAT_UNDEFINED) f_.GetPhysicalDeviceFormatProperties(gpu_, f, &has);
        if (r.buffer >= std::min(31u, limits_.maxVertexInputBindings) || a >= limits_.maxVertexInputAttributes || (has.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0) {
            failed("an attribute of vertex format " + std::to_string(r.format) + " from buffer " + std::to_string(r.buffer) + ", which this GPU does not read");
            return VK_NULL_HANDLE;
        }
        attributes[attributeCount++] = {a, r.buffer, f, r.offset};
        used |= 1u << r.buffer;
    }
    for (; used != 0; used &= used - 1) {
        const uint32_t b = uint32_t(__builtin_ctz(used));
        const LayoutRecord& l = s.layouts[b];
        bindings[bindingCount++] = {b, l.stride, l.step == 2 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (l.step == 2 && l.rate != 1) divisors[divisorCount++] = {b, l.rate};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT rates{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT};
    rates.vertexBindingDivisorCount = divisorCount, rates.pVertexBindingDivisors = divisors;
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (divisorCount != 0) input.pNext = &rates;
    input.vertexBindingDescriptionCount = bindingCount, input.pVertexBindingDescriptions = bindings;
    input.vertexAttributeDescriptionCount = attributeCount, input.pVertexAttributeDescriptions = attributes;

    static const VkPrimitiveTopology kTopologies[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                                      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = kTopologies[std::min(s.primitive, 4u)];
    assembly.primitiveRestartEnable = s.primitive == 2 || s.primitive == 4;
    VkPipelineViewportStateCreateInfo window{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    window.viewportCount = window.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = s.depthClamp != 0, raster.rasterizerDiscardEnable = s.rasterizes == 0;
    raster.polygonMode = s.outlined ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.cullMode = s.cull & 3;
    raster.frontFace = s.winding == 0 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.depthBiasEnable = s.biased != 0;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VkSampleCountFlagBits(kind.samples);
    samples.alphaToCoverageEnable = s.alphaToCoverage != 0, samples.alphaToOneEnable = s.alphaToOne != 0;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = s.depthCompare != 7 || s.depthWrite, depth.depthWriteEnable = s.depthWrite != 0, depth.depthCompareOp = VkCompareOp(s.depthCompare & 7);
    depth.stencilTestEnable = s.stencilTest != 0, depth.front = stencilOf(s.front), depth.back = stencilOf(s.back);
    VkPipelineColorBlendAttachmentState blends[8];
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    for (uint32_t i = 0; i < 8; i++) {
        blends[i] = blendOf(s.blend[i], kind.alpha >> i & 1);
        if (kind.color[i] != VK_FORMAT_UNDEFINED) blend.attachmentCount = i + 1;
        else blends[i].colorWriteMask = 0, blends[i].blendEnable = VK_FALSE;
    }
    blend.pAttachments = blends;
    const VkDynamicState moving[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                     VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 5, dynamic.pDynamicStates = moving;

    VkGraphicsPipelineCreateInfo c{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    c.stageCount = s.fragment != 0 ? 2 : 1, c.pStages = stages;
    c.pVertexInputState = &input, c.pInputAssemblyState = &assembly, c.pViewportState = &window, c.pRasterizationState = &raster, c.pMultisampleState = &samples;
    c.pDepthStencilState = &depth, c.pColorBlendState = &blend, c.pDynamicState = &dynamic;
    c.layout = p.layout, c.renderPass = pass;
    VkPipeline made = VK_NULL_HANDLE;
    failed("a pipeline", f_.CreateGraphicsPipelines(device_, cache_, 1, &c, nullptr, &made));
    unshared_++, madeLast_ = std::chrono::steady_clock::now();
    p.forTargets.emplace_back(n, made);   // (one the driver refuses is refused once)
    return made;
}

// --- the device -----------------------------------------------------------------------------------------------------------------------------------

bool Driver::open(PFN_vkGetInstanceProcAddr get, void* library, std::string* why) {
    library_ = library;
    auto bad = [&](const std::string& what) {
        *why = what;
        return false;
    };
#define ARCTURUS_VK_GET(name) f_.name = reinterpret_cast<PFN_vk##name>(get(from, "vk" #name));
    VkInstance from = VK_NULL_HANDLE;
    ARCTURUS_VK_GLOBAL(ARCTURUS_VK_GET)
    uint32_t version = VK_API_VERSION_1_0;
    if (f_.EnumerateInstanceVersion != nullptr) f_.EnumerateInstanceVersion(&version);
    if (f_.CreateInstance == nullptr || version < VK_API_VERSION_1_1) return bad("the system's Vulkan is older than 1.1");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = app.pEngineName = "Arcturus";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    if (const VkResult r = f_.CreateInstance(&ic, nullptr, &instance_)) return bad(std::string("no Vulkan: ") + nameOf(r));
    from = instance_;
    ARCTURUS_VK_INSTANCE(ARCTURUS_VK_GET)
#undef ARCTURUS_VK_GET
#define ARCTURUS_VK_CHECK(name) if (f_.name == nullptr) return bad("a driver without vk" #name);
    ARCTURUS_VK_INSTANCE(ARCTURUS_VK_CHECK)
    VkPhysicalDevice gpus[8];
    uint32_t count = 8;
    f_.EnumeratePhysicalDevices(instance_, &count, gpus);
    VkPhysicalDeviceSubgroupProperties group{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &group};
    int bestRank = -1;
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceSubgroupProperties g{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &g};
        f_.GetPhysicalDeviceProperties2(gpus[i], &p);
        if (p.properties.apiVersion < VK_API_VERSION_1_1 || p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
        VkQueueFamilyProperties families[16];
        uint32_t n = 16;
        f_.GetPhysicalDeviceQueueFamilyProperties(gpus[i], &n, families);
        constexpr VkQueueFlags kAll = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        uint32_t fam = 0;
        for (; fam < n && (families[fam].queueFlags & kAll) != kAll;) fam++;
        if (fam >= n) continue;
        const int rank = p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                         p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (rank > bestRank) {
            bestRank = rank;
            gpu_ = gpus[i];
            family_ = fam;
            props = p;
            group = g;
        }
    }
    if (gpu_ == VK_NULL_HANDLE) return bad("no GPU of Vulkan 1.1 that draws and computes in one queue");
    limits_ = props.properties.limits;
    name_ = props.properties.deviceName;
    f_.GetPhysicalDeviceMemoryProperties(gpu_, &memories_);

    // --- what it can do beside Vulkan 1.1 ---
    uint32_t extensionCount = 0;
    f_.EnumerateDeviceExtensionProperties(gpu_, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    f_.EnumerateDeviceExtensionProperties(gpu_, nullptr, &extensionCount, extensions.data());
    std::vector<const char*> asked;
    auto take = [&](const char* name) {
        for (const VkExtensionProperties& e : extensions) {
            if (strcmp(e.extensionName, name) != 0) continue;
            asked.push_back(name);
            return true;
        }
        return false;
    };
    VkPhysicalDeviceFeatures2 has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    void** last = &has.pNext;
    auto chain = [&](auto* s) { *last = s, last = &s->pNext; };
    VkPhysicalDeviceShaderDrawParametersFeatures parameters{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
    chain(&parameters);
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
    if (take("VK_EXT_shader_demote_to_helper_invocation")) chain(&demote);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT rates{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    if (take("VK_EXT_vertex_attribute_divisor")) chain(&rates);
    VkPhysicalDeviceSubgroupSizeControlFeatures sizes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlProperties sizeLimits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
    if (take("VK_EXT_subgroup_size_control")) {
        chain(&sizes);
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sizeLimits};
        f_.GetPhysicalDeviceProperties2(gpu_, &p);
    }
    namesFormats_ = take("VK_KHR_image_format_list");
    mirrorsOnce_ = take("VK_KHR_sampler_mirror_clamp_to_edge");
    if (given_.hardwareBuffer != nullptr) {
        // VK_EXT_queue_family_foreign is enabled if advertised, but omitted on some mobile DDKs when single-queue IGNORED is used.
        if (!take("VK_ANDROID_external_memory_android_hardware_buffer")) return bad(name_ + " takes no hardware buffer");
        (void)take("VK_EXT_queue_family_foreign");
    } else if (given_.at != nullptr && !take("VK_EXT_external_memory_host")) {
        return bad(name_ + " takes no memory by its address");
    }
    const bool stencils = take("VK_EXT_shader_stencil_export"), layers = take("VK_EXT_shader_viewport_index_layer");
    f_.GetPhysicalDeviceFeatures2(gpu_, &has);
    VkPhysicalDeviceFeatures& core = has.features;
    if (!core.robustBufferAccess) return bad(name_ + " reads outside its buffers: a driver without robustBufferAccess");
    auto need = [&](VkBool32 yes, uint32_t bit) { caps_.has |= yes ? bit : 0; };
    auto feature = [&](VkBool32 yes, uint32_t bit) { caps_.features |= yes ? bit : 0; };
    // Metal does not say how wide a SIMD-group is, and every GPU it runs on has 32: that, or as near as this one comes.
    // Only override requiredSubgroupSize when native subgroupSize exceeds 32 and subgroupSizeControl can narrow it.
    caps_.lanes = group.subgroupSize;
    if (sizes.subgroupSizeControl && (sizeLimits.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0) {
        const uint32_t clamped = std::clamp(32u, sizeLimits.minSubgroupSize, sizeLimits.maxSubgroupSize);
        if (clamped != group.subgroupSize || group.subgroupSize > 32) {
            caps_.lanes = lanesAsked_ = clamped;
        }
    }
    // (a quad is of 4)
    if (caps_.lanes >= 4 && group.subgroupSize >= 4 && (group.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0) {
        caps_.has |= uint32_t(group.supportedOperations & 0xff) << 16;
        need(caps_.lanes <= 32, kNeedsNarrow);
        need(group.subgroupSize <= 32, kNeedsNarrowInDraws);
        need((group.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) != 0, kNeedsGroupsInFragment);
        need((group.supportedStages & VK_SHADER_STAGE_VERTEX_BIT) != 0 && (group.quadOperationsInAllStages || (group.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) == 0), kNeedsGroupsInVertex);
    }
    need(parameters.shaderDrawParameters, kNeedsDrawParameters);
    need(core.dualSrcBlend, kNeedsDualSource);
    need(core.sampleRateShading, kNeedsPerSample);
    need(core.shaderClipDistance, kNeedsClipDistance);
    need(core.shaderStorageImageReadWithoutFormat, kNeedsAnyFormatRead);
    need(core.shaderStorageImageWriteWithoutFormat, kNeedsAnyFormatWritten);
    need(core.geometryShader, kNeedsGeometry);
    need(core.imageCubeArray, kNeedsCubeArray);
    need(core.fragmentStoresAndAtomics && core.vertexPipelineStoresAndAtomics, kNeedsStores);
    need(core.shaderStorageImageExtendedFormats, kNeedsMoreFormats);
    caps_.shaders = (demote.shaderDemoteToHelperInvocation ? kHasDemote : 0) | (stencils ? kHasStencilExport : 0) | (layers ? kHasLayerFromVertex : 0);
    feature(core.depthClamp, kDepthClamp);
    feature(core.fillModeNonSolid, kOutlines);
    feature(core.occlusionQueryPrecise, kPreciseCounts);
    feature(rates.vertexAttributeInstanceRateDivisor, kInstanceRates);
    feature(core.samplerAnisotropy, kAnisotropy);
    feature(core.alphaToOne, kAlphaToOne);
    feature(core.depthBiasClamp, kDepthBiasClamp);
    feature(core.shaderStorageImageWriteWithoutFormat && core.shaderStorageImageReadWithoutFormat && does(formatOf(80), kUsedStorage), kStoresBgra);
    preciseCounts_ = core.occlusionQueryPrecise;
    caps_.uniformAlign = std::max<uint32_t>(4, uint32_t(limits_.minUniformBufferOffsetAlignment));
    caps_.storageAlign = std::max<uint32_t>(4, uint32_t(limits_.minStorageBufferOffsetAlignment));
    caps_.samples = limits_.framebufferColorSampleCounts & limits_.framebufferDepthSampleCounts & limits_.framebufferStencilSampleCounts;
    caps_.threads = limits_.maxComputeWorkGroupInvocations;
    for (uint32_t i = 0; i < 3; i++) caps_.side[i] = limits_.maxComputeWorkGroupSize[i];
    caps_.sharedBytes = limits_.maxComputeSharedMemorySize;

    const float first = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = family_, q.queueCount = 1, q.pQueuePriorities = &first;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &has};   // (what it has is what is asked for)
    dc.queueCreateInfoCount = 1, dc.pQueueCreateInfos = &q;
    dc.enabledExtensionCount = uint32_t(asked.size()), dc.ppEnabledExtensionNames = asked.data();
    if (const VkResult r = f_.CreateDevice(gpu_, &dc, nullptr, &device_)) return bad(name_ + ": " + nameOf(r));
#define ARCTURUS_VK_GET(name) f_.name = reinterpret_cast<PFN_vk##name>(f_.GetDeviceProcAddr(device_, "vk" #name));
    ARCTURUS_VK_DEVICE(ARCTURUS_VK_GET)
    ARCTURUS_VK_DEVICE(ARCTURUS_VK_CHECK)
#undef ARCTURUS_VK_GET
#undef ARCTURUS_VK_CHECK
    f_.GetDeviceQueue(device_, family_, 0, &queue_);
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pc.queueFamilyIndex = family_;
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ca.commandBufferCount = 1;
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkPipelineCacheCreateInfo cc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    std::vector<uint8_t> known;
    if (given_.compiled != nullptr) known = given_.compiled->have();
    cc.initialDataSize = known.size(), cc.pInitialData = known.data();
    VkResult r = f_.CreateCommandPool(device_, &pc, nullptr, &commands_);
    ca.commandPool = commands_;
    if (r == VK_SUCCESS) r = f_.AllocateCommandBuffers(device_, &ca, &cb_);
    if (r == VK_SUCCESS) r = f_.CreateFence(device_, &fc, nullptr, &fence_);
    if (r == VK_SUCCESS) r = f_.CreatePipelineCache(device_, &cc, nullptr, &cache_);
    if (r != VK_SUCCESS) return bad(name_ + ": " + nameOf(r));
    if (given_.at != nullptr && !takeGiven(get, why)) return false;
    if (allocate(kPage, &zeros_) == nullptr) return bad(name_ + " gives no memory both sides see");
    memory_[zeros_].own = true;
    return true;
}

void Driver::shareCompiled(bool atOnce) {
    if (given_.compiled == nullptr || unshared_ == 0 || cache_ == VK_NULL_HANDLE) return;
    if (!atOnce && std::chrono::steady_clock::now() - madeLast_ < std::chrono::seconds(1)) return;
    unshared_ = 0;
    // (others have added theirs since this device began)
    std::lock_guard<std::mutex> g(given_.compiled->adding);
    const std::vector<uint8_t> known = given_.compiled->have();
    VkPipelineCacheCreateInfo c{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (known.size() < Compiled::kMost) c.initialDataSize = known.size(), c.pInitialData = known.data();
    VkPipelineCache all = VK_NULL_HANDLE;
    if (f_.CreatePipelineCache(device_, &c, nullptr, &all) != VK_SUCCESS) return;
    size_t bytes = 0;
    std::vector<uint8_t> data;
    if (f_.MergePipelineCaches(device_, all, 1, &cache_) == VK_SUCCESS && f_.GetPipelineCacheData(device_, all, &bytes, nullptr) == VK_SUCCESS) {
        data.resize(bytes);
        if (f_.GetPipelineCacheData(device_, all, &bytes, data.data()) == VK_SUCCESS) data.resize(bytes), given_.compiled->keep(std::move(data));
    }
    f_.DestroyPipelineCache(device_, all, nullptr);
}

Driver::~Driver() {
    if (stuck_) return;   // (nothing may be taken from under a GPU that is still at it)
    if (device_ != VK_NULL_HANDLE && f_.DeviceWaitIdle != nullptr) {
        f_.DeviceWaitIdle(device_);
        shareCompiled(true);
        for (auto& [id, i] : imageOf_) dropImage(i);
        cleanUp();
        for (const Frame& f : frames_) f_.DestroyFramebuffer(device_, f.frame, nullptr);
        for (const auto& [kind, pass] : passes_) f_.DestroyRenderPass(device_, pass, nullptr);
        for (const auto& [id, p] : pipelineOf_) {
            if (p.whole != VK_NULL_HANDLE) f_.DestroyPipeline(device_, p.whole, nullptr);
            for (const auto& [kind, made] : p.forTargets) f_.DestroyPipeline(device_, made, nullptr);
            f_.DestroyPipelineLayout(device_, p.layout, nullptr);
        }
        for (const auto& [id, s] : shaderOf_) {
            f_.DestroyShaderModule(device_, s.module, nullptr);
            for (const SetLayout& l : s.sets) f_.DestroyDescriptorSetLayout(device_, l.layout, nullptr);
        }
        for (const auto& [id, s] : samplerOf_) f_.DestroySampler(device_, s, nullptr);
        for (const VkDescriptorPool p : pools_) f_.DestroyDescriptorPool(device_, p, nullptr);
        for (const VkQueryPool q : queries_) f_.DestroyQueryPool(device_, q, nullptr);
        for (Heap& h : images_) {
            for (const Heap::Piece& p : h.pieces()) f_.FreeMemory(device_, p.memory, nullptr);
        }
        for (const auto& [id, m] : memory_) {
            if (m.alone != VK_NULL_HANDLE) f_.DestroyBuffer(device_, m.alone, nullptr);
        }
        if (givenMemory_ != VK_NULL_HANDLE) f_.FreeMemory(device_, givenMemory_, nullptr);
        for (const Heap::Piece& p : shared_.pieces()) f_.DestroyBuffer(device_, p.buffer, nullptr), f_.FreeMemory(device_, p.memory, nullptr);
        f_.DestroyPipelineCache(device_, cache_, nullptr);
        f_.DestroyFence(device_, fence_, nullptr);
        f_.DestroyCommandPool(device_, commands_, nullptr);
        f_.DestroyDevice(device_, nullptr);
    }
    if (instance_ != VK_NULL_HANDLE && f_.DestroyInstance != nullptr) f_.DestroyInstance(instance_, nullptr);
    if (library_ != nullptr) dlclose(library_);
}

namespace {
std::unique_ptr<Driver> openOne(void* get, bool foreign, const Given& given, std::string* why) {
    void* library = nullptr;
    if (get == nullptr) {
        for (const char* name : {"libvulkan.so", "libvulkan.so.1", "libvulkan.dylib"}) {
            if ((library = dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr) break;
        }
        if (library != nullptr) get = dlsym(library, "vkGetInstanceProcAddr");
        if (get == nullptr) {
            *why = "no Vulkan library on this system";
            if (library != nullptr) dlclose(library);
            return nullptr;
        }
    }
    auto d = std::make_unique<Driver>(foreign, given);
    if (!d->open(reinterpret_cast<PFN_vkGetInstanceProcAddr>(get), library, why)) return nullptr;
    return d;
}
}  // namespace

std::unique_ptr<Link> openDriver(void* get, bool foreign, std::string* why) { return openOne(get, foreign, {}, why); }
std::unique_ptr<Driver> openDriver(void* get, const Given& given, std::string* why) { return openOne(get, true, given, why); }

}  // namespace arcturus::engine::vulkan

// SPDX-License-Identifier: MIT
//
// The work of a stream, one record after another into one command buffer, and the waits between them: a pass begins, a
// dispatch or a copy starts, when what it reads has been written and not before, and nothing else waits for anything.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "vulkan/driver/driver.hpp"

namespace arcturus::engine::vulkan {

constexpr uint64_t kPatience = 5000000000;   // ns, for the GPU

namespace {

constexpr VkAccessFlags kWrites = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                  VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
constexpr VkPipelineStageFlags kShaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags kDepthTests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
constexpr uint32_t kQueries = 256;   // of a pool

VkPipelineStageFlags stageOf(const BoundRecord& b, bool kernel) {
    return kernel ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : b.set < 2 ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
}

}  // namespace

struct Driver::Reader {
    const uint64_t* next;
    const uint64_t* end;
    const Record* record = nullptr;

    // the next record; false at the end, and with *TORN where what follows is none
    bool step(bool* torn) {
        if (next == end) return false;
        record = reinterpret_cast<const Record*>(next);
        if (record->bytes < sizeof(Record) || record->bytes % 8 != 0 || record->bytes / 8 > size_t(end - next)) return !(*torn = true);
        next += record->bytes / 8;
        return true;
    }
    // its fields, with BEYOND bytes after them
    template <typename T>
    const T* as(uint64_t beyond = 0) const {
        const uint64_t after = record->bytes - sizeof(Record);
        return after >= sizeof(T) && beyond <= after - sizeof(T) ? reinterpret_cast<const T*>(record + 1) : nullptr;
    }
    // a draw's or a dispatch's, with all it says it has
    const DrawRecord* draw() const {
        const DrawRecord* d = as<DrawRecord>();
        if (d == nullptr || d->bounds > 256 || d->vertexBuffers > 31 || d->pushes > 32) return nullptr;
        return as<DrawRecord>(d->bounds * sizeof(BoundRecord) + d->vertexBuffers * sizeof(VertexBufferRecord) + 4 * d->pushes);
    }
    const DispatchRecord* dispatch() const {
        const DispatchRecord* d = as<DispatchRecord>();
        if (d == nullptr || d->bounds > 256 || d->pushes > 32) return nullptr;
        return as<DispatchRecord>(d->bounds * sizeof(BoundRecord) + 4 * d->pushes);
    }
};

// --- waits -------------------------------------------------------------------------------------------------------------------------------

void Driver::use(Image& i, uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers, VkImageLayout layout, VkPipelineStageFlags stages, VkAccessFlags access) {
    const VkAccessFlags writes = access & kWrites;
    if (stages & kShaders) access |= VK_ACCESS_SHADER_READ_BIT;
    if (i.is.layers == 1) layer = 0;   // (a view of a volume's plane names it as a layer)
    const uint32_t lastLevel = std::min(level + levels, i.is.levels), lastLayer = std::min(layer + layers, i.is.layers);
    for (uint32_t l = level; l < lastLevel; l++) {
        for (uint32_t k = layer; k < lastLayer; k++) {
            Part& p = i.parts[l * i.is.layers + k];
            const bool moves = p.layout != layout;
            if (moves || (p.wrote & ~0u && (stages & ~p.seenBy) != 0) || (writes != 0 && (p.wrote | p.read) != 0)) {
                if (p.batch == batch_) barrier();   // (one barrier has one wait for a part)
                p.batch = batch_;
                from_ |= p.wrote | (writes != 0 || moves ? p.read : 0);
                to_ |= stages;
                VkImageMemoryBarrier* last = imageBarriers_.empty() ? nullptr : &imageBarriers_.back();
                if (last != nullptr && last->image == i.image && last->subresourceRange.baseMipLevel == l && last->oldLayout == p.layout && last->newLayout == layout &&
                    last->subresourceRange.baseArrayLayer + last->subresourceRange.layerCount == k && last->dstAccessMask == access) {
                    last->subresourceRange.layerCount++;
                    last->srcAccessMask |= p.how;
                } else {
                    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    b.srcAccessMask = p.how, b.dstAccessMask = access;
                    b.oldLayout = p.layout, b.newLayout = layout;
                    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image = i.image;
                    b.subresourceRange = {i.format.aspects, l, 1, k, 1};
                    imageBarriers_.push_back(b);
                }
                // (a new layout is written as anything is: whoever comes next in another stage waits for this one)
                if (moves) p.wrote = stages, p.how = 0, p.seenBy = 0, p.read = 0;
                p.seenBy |= stages;
                p.layout = layout;
            }
            if (writes != 0) p.wrote = stages, p.how = writes, p.seenBy = 0, p.read = 0;
            else p.read |= stages;
        }
    }
}

void Driver::useBuffers(VkPipelineStageFlags stages, VkAccessFlags access) {
    if (stages == 0) return;
    const VkAccessFlags writes = access & kWrites;
    auto& b = buffers_;
    if ((b.wrote != 0 && ((stages & ~b.seenBy) != 0 || (access & ~writes & ~b.seenAs) != 0)) || (writes != 0 && (b.wrote | b.read) != 0)) {
        from_ |= b.wrote | (writes != 0 ? b.read : 0);
        to_ |= stages;
        memoryBarrier_.srcAccessMask |= b.how;
        memoryBarrier_.dstAccessMask |= access;
        b.seenBy |= stages, b.seenAs |= access;
    }
    if (writes != 0) b.wrote = stages, b.how = writes, b.seenBy = 0, b.seenAs = 0, b.read = 0;
    else b.read |= stages;
}

void Driver::barrier() {
    batch_++;
    if (to_ == 0) return;
    const bool memory = memoryBarrier_.dstAccessMask != 0;
    memoryBarrier_.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    f_.CmdPipelineBarrier(cb_, from_ != 0 ? from_ : VkPipelineStageFlags(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT), to_, 0, memory ? 1 : 0, &memoryBarrier_, 0, nullptr,
                          uint32_t(imageBarriers_.size()), imageBarriers_.data());
    from_ = to_ = 0;
    memoryBarrier_ = {};
    imageBarriers_.clear();
}

// --- memory -------------------------------------------------------------------------------------------------------------------------------------

bool Driver::range(const Place& p, uint64_t bytes, Range* out) {
    const Memory* m = find(memory_, p.memory, "memory");
    if (m == nullptr) return false;
    const uint64_t most = m->alone != VK_NULL_HANDLE ? m->bytes : m->room.bytes;
    if (p.offset > most || bytes > most - p.offset) return failed(std::to_string(bytes) + " bytes at " + std::to_string(p.offset) + " of " + std::to_string(most));
    if (m->alone != VK_NULL_HANDLE) return *out = Range{m->alone, p.offset, m->at + p.offset}, true;
    const Heap::Piece& piece = shared_[m->room.piece];
    *out = Range{piece.buffer, m->room.at + p.offset, piece.at + m->room.at + p.offset};
    return true;
}
bool Driver::scratch(uint64_t bytes, Range* out) {
    Heap::Room r;
    if (!room(bytes, &r)) return false;
    scratch_.push_back(r);
    *out = Range{shared_[r.piece].buffer, r.at, shared_[r.piece].at + r.at};
    return true;
}

bool Driver::playRows(const RowsRecord& r, bool up) {
    Image* i = find(imageOf_, r.image, "an image");
    if (i == nullptr) return false;
    const Format& f = i->format;
    const bool stencil = r.plane == 1;
    if (r.plane > 1 || (stencil && (f.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) == 0) || r.level >= i->is.levels || r.layer >= i->is.layers || r.layers != 1 || r.depth != 1 ||
        r.z >= std::max(1u, i->is.depth >> r.level) || i->is.samples != 1) {
        return failed("rows of no part of an image");
    }
    const uint32_t w = std::max(1u, i->is.width >> r.level), h = std::max(1u, i->is.height >> r.level);
    const Rect& a = r.at;
    auto whole = [](uint32_t at, uint32_t length, uint32_t side, uint32_t block) { return at % block == 0 && (length % block == 0 || at + length == side); };
    if (a.width == 0 || a.height == 0 || a.x > w || a.width > w - a.x || a.y > h || a.height > h - a.y || !whole(a.x, a.width, w, f.blockW) || !whole(a.y, a.height, h, f.blockH)) {
        return failed("rows outside their image");
    }
    const uint32_t texel = stencil ? 1 : f.bytes, rows = (a.height + f.blockH - 1) / f.blockH;
    const uint64_t row = uint64_t((a.width + f.blockW - 1) / f.blockW) * texel;
    if (rows > 1 && (r.rowBytes < row || r.rowBytes > UINT32_MAX)) return failed("rows " + std::to_string(r.rowBytes) + " bytes apart, " + std::to_string(row) + " long");
    Range from, apart;
    uint64_t pitch = rows > 1 ? r.rowBytes : row;
    std::vector<VkBufferCopy> each;
    if (r.memory.memory != 0) {
        if (!range(r.memory, (rows - 1) * pitch + row, &from)) return false;
        // Vulkan counts texels from one row to the next, and has the first at a whole number of them: other rows go by way of such
        const uint64_t whole = f.aspects != VK_IMAGE_ASPECT_COLOR_BIT ? 4 : 1;
        if (pitch % texel != 0 || from.offset % texel != 0 || from.offset % whole != 0) {
            apart = from;
            if (!scratch(rows * row, &from)) return false;
            for (uint32_t y = 0; y < rows; y++) {
                const uint64_t theirs = apart.offset + y * pitch, ours = from.offset + y * row;
                each.push_back(up ? VkBufferCopy{theirs, ours, row} : VkBufferCopy{ours, theirs, row});
            }
            pitch = row;
            if (up) {
                useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                barrier();
                f_.CmdCopyBuffer(cb_, apart.buffer, from.buffer, rows, each.data());
            }
        }
        useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, up ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT);
    } else if (foreign_) {
        return failed("rows of another process");
    } else {
        // rows of this process that the driver has no name for: through some it has
        if (!scratch(rows * row, &from)) return false;
        auto* theirs = reinterpret_cast<uint8_t*>(uintptr_t(r.memory.offset));
        if (up) for (uint32_t y = 0; y < rows; y++) memcpy(from.at + y * row, theirs + y * pitch, size_t(row));
        else after_.push_back(Row{from.at, theirs, row, row, pitch, rows});
        pitch = row;
    }
    const VkImageLayout layout = up ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    use(*i, r.level, 1, r.layer, 1, layout, VK_PIPELINE_STAGE_TRANSFER_BIT, up ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT);
    barrier();
    VkBufferImageCopy c{};
    c.bufferOffset = from.offset;
    c.bufferRowLength = uint32_t(pitch / texel) * f.blockW;
    c.imageSubresource = {VkImageAspectFlags(stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : f.aspects & ~VK_IMAGE_ASPECT_STENCIL_BIT), r.level, r.layer, 1};
    c.imageOffset = {int32_t(a.x), int32_t(a.y), int32_t(r.z)};
    c.imageExtent = {a.width, a.height, 1};
    if (up) f_.CmdCopyBufferToImage(cb_, from.buffer, i->image, layout, 1, &c);
    else f_.CmdCopyImageToBuffer(cb_, i->image, layout, from.buffer, 1, &c);
    if (!up && !each.empty()) {
        useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier();
        f_.CmdCopyBuffer(cb_, from.buffer, apart.buffer, rows, each.data());
    }
    return true;
}

bool Driver::playCopy(const CopyRecord& r) {
    Range from, to;
    if (r.bytes == 0) return true;
    if (!range(r.from, r.bytes, &from) || !range(r.to, r.bytes, &to)) return false;
    useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    if (from.buffer == to.buffer && from.offset < to.offset + r.bytes && to.offset < from.offset + r.bytes) {
        // (onto itself: through somewhere else)
        Range by;
        if (!scratch(r.bytes, &by)) return false;
        const VkBufferCopy out{from.offset, by.offset, r.bytes}, in{by.offset, to.offset, r.bytes};
        f_.CmdCopyBuffer(cb_, from.buffer, by.buffer, 1, &out);
        useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier();
        f_.CmdCopyBuffer(cb_, by.buffer, to.buffer, 1, &in);
        return true;
    }
    const VkBufferCopy c{from.offset, to.offset, r.bytes};
    f_.CmdCopyBuffer(cb_, from.buffer, to.buffer, 1, &c);
    return true;
}

bool Driver::playFill(const FillRecord& r) {
    Range to;
    if (r.bytes == 0) return true;
    if (!range(r.at, r.bytes, &to)) return false;
    useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    // whole words are filled, and the bytes at either end that make none copied
    const uint64_t head = std::min<uint64_t>(-to.offset & 3, r.bytes), words = (r.bytes - head) & ~3ull, tail = r.bytes - head - words;
    if (words != 0) f_.CmdFillBuffer(cb_, to.buffer, to.offset + head, words, (r.value & 0xff) * 0x01010101u);
    if (head + tail == 0) return true;
    Range some;
    if (!scratch(8, &some)) return false;
    memset(some.at, int(r.value & 0xff), 8);
    const VkBufferCopy ends[2] = {{some.offset, to.offset, head}, {some.offset, to.offset + head + words, tail}};
    for (const VkBufferCopy& c : ends) {
        if (c.size != 0) f_.CmdCopyBuffer(cb_, some.buffer, to.buffer, 1, &c);
    }
    return true;
}

// whether a copy within one image takes what it writes
static bool meet(const BlitRecord& r) {
    const Rect &a = r.source, &b = r.target;
    return r.fromZ == r.toZ && a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

// ...by way of an image of its own, which goes when the work is done
bool Driver::playApart(const BlitRecord& r) {
    const ImageRecord like = imageOf_[r.from].is;
    const uint32_t own = nextOwn_++;
    if (like.samples != 1 || !addImage(ImageRecord{own, 2, like.format, r.source.width, r.source.height, 1, 1, 1, 1, 0})) return failed("a copy of an image onto itself");
    BlitRecord out = r, in = r;
    out.to = own, out.toLevel = out.toLayer = out.toZ = out.linear = out.turn = 0;
    in.from = own, in.fromLevel = in.fromLayer = in.fromZ = 0;
    out.target = in.source = Rect{0, 0, r.source.width, r.source.height};
    const bool ok = playBlit(out) && playBlit(in);
    dropImage(imageOf_[own]);
    imageOf_.erase(own);
    return ok;
}

// A copy turned round. Mirrors are the scaled copy's, which may run backwards. A quarter turn Vulkan has not: a line of the one
// image is a line across the other, and between them they lie in memory one after another
bool Driver::playTurn(const BlitRecord& r) {
    Image &from = imageOf_[r.from], &to = imageOf_[r.to];
    const uint32_t w = r.source.width, h = r.source.height, texel = from.format.bytes;
    const bool quarter = r.turn == 1 || r.turn == 3;
    if (r.turn > 5 || from.is.samples != 1 || from.format.aspects != VK_IMAGE_ASPECT_COLOR_BIT || from.format.blockW * from.format.blockH != 1 || r.target.width != (quarter ? h : w) ||
        r.target.height != (quarter ? w : h)) {
        return failed("a turned copy that is more than one");
    }
    if (r.from == r.to && r.fromLevel == r.toLevel && r.fromLayer == r.toLayer) return playApart(r);
    const VkImageLayout source = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    use(from, r.fromLevel, 1, r.fromLayer, 1, source, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    use(to, r.toLevel, 1, r.toLayer, 1, target, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkImageSubresourceLayers a{VK_IMAGE_ASPECT_COLOR_BIT, r.fromLevel, r.fromLayer, 1}, b{VK_IMAGE_ASPECT_COLOR_BIT, r.toLevel, r.toLayer, 1};
    const VkOffset3D at{int32_t(r.source.x), int32_t(r.source.y), int32_t(r.fromZ)}, into{int32_t(r.target.x), int32_t(r.target.y), int32_t(r.toZ)};
    if (!quarter) {
        barrier();
        VkImageBlit c{};
        c.srcSubresource = a, c.dstSubresource = b;
        c.srcOffsets[0] = at, c.srcOffsets[1] = {at.x + int32_t(w), at.y + int32_t(h), at.z + 1};
        c.dstOffsets[0] = into, c.dstOffsets[1] = {into.x + int32_t(w), into.y + int32_t(h), into.z + 1};
        if (r.turn != 5) std::swap(c.srcOffsets[0].x, c.srcOffsets[1].x);
        if (r.turn != 4) std::swap(c.srcOffsets[0].y, c.srcOffsets[1].y);
        f_.CmdBlitImage(cb_, from.image, source, to.image, target, 1, &c, VK_FILTER_NEAREST);
        return true;
    }
    Range lines;
    if (!scratch(uint64_t(w) * h * texel, &lines)) return false;
    useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    std::vector<VkBufferImageCopy> across;
    if (r.turn == 1) {
        // (to the right: a row becomes a column, the last one the first)
        const VkBufferImageCopy whole{lines.offset, w, 0, a, at, {w, h, 1}};
        f_.CmdCopyImageToBuffer(cb_, from.image, source, lines.buffer, 1, &whole);
        for (uint32_t y = 0; y < h; y++) across.push_back({lines.offset + uint64_t(y) * w * texel, 1, 0, b, {into.x + int32_t(h - 1 - y), into.y, into.z}, {1, w, 1}});
    } else {
        for (uint32_t x = 0; x < w; x++) across.push_back({lines.offset + uint64_t(w - 1 - x) * h * texel, 1, 0, a, {at.x + int32_t(x), at.y, at.z}, {1, h, 1}});
        f_.CmdCopyImageToBuffer(cb_, from.image, source, lines.buffer, w, across.data());
        across.assign(1, {lines.offset, h, 0, b, into, {h, w, 1}});
    }
    useBuffers(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    barrier();
    f_.CmdCopyBufferToImage(cb_, lines.buffer, to.image, target, uint32_t(across.size()), across.data());
    return true;
}

bool Driver::playBlit(const BlitRecord& r) {
    Image *from = find(imageOf_, r.from, "an image"), *to = find(imageOf_, r.to, "an image");
    if (from == nullptr || to == nullptr) return false;
    auto holds = [](const Image& i, uint32_t level, uint32_t layer, uint32_t z, const Rect& a) {
        if (level >= i.is.levels || layer >= i.is.layers || z >= std::max(1u, i.is.depth >> level)) return false;
        const uint32_t w = std::max(1u, i.is.width >> level), h = std::max(1u, i.is.height >> level);
        return a.width != 0 && a.height != 0 && a.x <= w && a.width <= w - a.x && a.y <= h && a.height <= h - a.y;
    };
    if (!holds(*from, r.fromLevel, r.fromLayer, r.fromZ, r.source) || !holds(*to, r.toLevel, r.toLayer, r.toZ, r.target)) return failed("a copy outside its images");
    if (from->format.bytes != to->format.bytes || from->format.aspects != to->format.aspects || to->is.samples != 1) return failed("a copy between images unlike each other");
    if (r.turn != 0) return playTurn(r);
    const bool one = from == to && r.fromLevel == r.toLevel && r.fromLayer == r.toLayer;
    if (one && meet(r)) return playApart(r);
    const VkImageLayout source = one ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target = one ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (!one) use(*from, r.fromLevel, 1, r.fromLayer, 1, source, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    use(*to, r.toLevel, 1, r.toLayer, 1, target, VK_PIPELINE_STAGE_TRANSFER_BIT, one ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    const VkImageSubresourceLayers a{from->format.aspects, r.fromLevel, r.fromLayer, 1}, b{to->format.aspects, r.toLevel, r.toLayer, 1};
    const VkOffset3D at{int32_t(r.source.x), int32_t(r.source.y), int32_t(r.fromZ)}, into{int32_t(r.target.x), int32_t(r.target.y), int32_t(r.toZ)};
    const VkExtent3D size{r.source.width, r.source.height, 1};
    const bool scaled = r.source.width != r.target.width || r.source.height != r.target.height;
    if (from->is.samples != 1) {
        if (scaled || from->format.vk != to->format.vk || from->format.aspects != VK_IMAGE_ASPECT_COLOR_BIT) return failed("a resolve that is more than one");
        const VkImageResolve c{a, at, b, into, size};
        f_.CmdResolveImage(cb_, from->image, source, to->image, target, 1, &c);
    } else if (!scaled) {
        const VkImageCopy c{a, at, b, into, size};
        f_.CmdCopyImage(cb_, from->image, source, to->image, target, 1, &c);
    } else {
        VkFormatProperties can;
        f_.GetPhysicalDeviceFormatProperties(gpu_, from->format.vk, &can);
        const VkFormatFeatureFlags needs = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | (r.linear ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
        if (needs & ~can.optimalTilingFeatures) return failed("a scaled copy of pixel format " + std::to_string(from->is.format) + ", which this GPU does not do");
        VkImageBlit c{};
        c.srcSubresource = a, c.dstSubresource = b;
        c.srcOffsets[0] = at, c.srcOffsets[1] = {at.x + int32_t(r.source.width), at.y + int32_t(r.source.height), at.z + 1};
        c.dstOffsets[0] = into, c.dstOffsets[1] = {into.x + int32_t(r.target.width), into.y + int32_t(r.target.height), into.z + 1};
        f_.CmdBlitImage(cb_, from->image, source, to->image, target, 1, &c, r.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    return true;
}

// --- what is bound ----------------------------------------------------------------------------------------------------------------------------------

// The view a record names, or for none one of zeros in the shape it asks for (made here, outside a pass). 0: neither
uint32_t Driver::viewOf(const BoundRecord& b) {
    if (b.object == 0 && b.kind == Bound::kInput) return 0;
    if (b.object != 0) return viewOf_.count(b.object) != 0 && (b.kind != Bound::kInput || b.set == 3) ? b.object : 0;
    const uint64_t key = (b.offset & 0xffffff) | uint64_t(b.kind == Bound::kImage) << 32;
    for (const auto& [shape, view] : nothings_) {
        if (shape == key) return view;
    }
    const uint32_t dim = b.offset & 0xff, array = b.offset >> 8 & 0xff, element = b.offset >> 16 & 0xff;
    const uint32_t type = dim == kTexDim1D ? (array ? 1 : 0) : dim == kTexDim3D ? 7 : dim == kTexDimCube ? (array ? 6 : 5) : dim == kTexDimMS ? 4 : array ? 3 : 2;
    const uint32_t layers = type == 5 || type == 6 ? 6 : 1, format = element == kElemUint ? 73 : element == kElemInt ? 74 : 70;
    const uint32_t usage = b.kind == Bound::kImage ? kUsedStorage : kUsedSampled, image = nextOwn_++, view = nextOwn_++;
    if (!addImage(ImageRecord{image, type, format, 1, 1, 1, 1, layers, type == 4 ? 4u : 1u, usage}) ||
        !addView(ViewRecord{view, image, type, format, {2, 3, 4, 5}, 0, 1, 0, layers, usage})) {
        return 0;
    }
    Image& i = imageOf_[image];
    use(i, 0, 1, 0, layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier();
    const VkClearColorValue zeros{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    f_.CmdClearColorImage(cb_, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zeros, 1, &all);
    nothings_.emplace_back(key, view);
    return view;
}

// What an image is used as in a pass decides the one layout it has there
bool Driver::look(const BoundRecord* bounds, uint32_t count) {
    for (uint32_t n = 0; n < count; n++) {
        const BoundRecord& b = bounds[n];
        if (b.kind > Bound::kInput || b.set > 3) return failed("something bound that is nothing");
        if (b.kind != Bound::kTexture && b.kind != Bound::kImage) continue;
        const uint32_t v = viewOf(b);
        if (v == 0 || (viewOf_[v].is.usage & (b.kind == Bound::kImage ? kUsedStorage : kUsedSampled)) == 0) return failed("a view that is not there, or not for this");
        inPass_[viewOf_[v].is.image] |= b.kind == Bound::kImage ? kStoredThere : kSampledThere;
    }
    return true;
}
VkImageLayout Driver::layoutOf(uint32_t image, bool stored) {
    return !stored && inPass_[image] == kSampledThere ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
}
bool Driver::useImages(const BoundRecord* bounds, uint32_t count, bool kernel, bool stored) {
    for (uint32_t n = 0; n < count; n++) {
        const BoundRecord& b = bounds[n];
        if (b.kind != (stored ? Bound::kImage : Bound::kTexture)) continue;
        const ViewRecord& v = viewOf_[viewOf(b)].is;
        use(imageOf_[v.image], v.level, v.levels, v.layer, v.layers, layoutOf(v.image, stored), stageOf(b, kernel),
            stored ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT);
    }
    return true;
}

bool Driver::newSet(VkDescriptorSetLayout layout, VkDescriptorSet* out) {
    VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    a.descriptorSetCount = 1, a.pSetLayouts = &layout;
    for (;; pool_++) {
        const bool isNew = pool_ == pools_.size();
        if (isNew) {
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2048},
                                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},   {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 128}};
            VkDescriptorPoolCreateInfo c{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            c.maxSets = 1024, c.poolSizeCount = 6, c.pPoolSizes = sizes;
            VkDescriptorPool p;
            if (!failed("a pool of sets", f_.CreateDescriptorPool(device_, &c, nullptr, &p))) return false;
            pools_.push_back(p);
        }
        a.descriptorPool = pools_[pool_];
        const VkResult r = f_.AllocateDescriptorSets(device_, &a, out);
        if (r == VK_SUCCESS) return true;
        if (isNew || (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL)) return failed("a set", r);
    }
}

bool Driver::bindSets(const Pipeline& p, const BoundRecord* bounds, uint32_t count) {
    if (computes_ != p.kernel) {
        computes_ = p.kernel;
        for (auto& b : bound_) b.layout = VK_NULL_HANDLE;
    }
    std::vector<BoundRecord>& of = scratchBounds_;
    bool stays = true;
    for (uint32_t set = 0; set < (p.kernel ? 2u : p.state.fragment != 0 ? 4u : 2u); set++) {
        const SetLayout& l = p.sets[set];
        auto& now = bound_[set];
        // (a set stays bound as long as it and those before it are laid out as they were)
        stays = stays && now.layout == l.layout;
        if (l.bindings == 0) {
            now.layout = l.layout;
            now.bounds.clear();
            continue;
        }
        of.clear();
        for (uint32_t n = 0; n < count; n++) {
            if (bounds[n].set == set) of.push_back(bounds[n]);
        }
        uint32_t known = 0, seen[4] = {};
        for (const BoundRecord& b : of) {
            if (b.binding >= 128 || l.kinds[b.binding] != uint32_t(b.kind) + 1 || (seen[b.binding / 32] >> b.binding % 32 & 1) != 0) break;
            seen[b.binding / 32] |= 1u << b.binding % 32;
            known++;
        }
        if (known != of.size()) return failed("something bound where the shader has something else");
        if (of.size() != l.bindings) return failed("a set of " + std::to_string(l.bindings) + " bindings given " + std::to_string(of.size()));
        if (stays && now.bounds.size() == of.size() && memcmp(now.bounds.data(), of.data(), of.size() * sizeof(BoundRecord)) == 0) continue;
        VkDescriptorSet s;
        if (!newSet(l.layout, &s)) return false;
        VkWriteDescriptorSet writes[128];
        VkDescriptorBufferInfo buffers[128];
        VkDescriptorImageInfo images[128];
        for (uint32_t n = 0; n < of.size(); n++) {
            const BoundRecord& b = of[n];
            VkWriteDescriptorSet& w = writes[n];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, b.binding, 0, 1, descriptorOf(b.kind), &images[n], &buffers[n], nullptr};
            images[n] = {};
            if (b.kind == Bound::kUniform || b.kind == Bound::kStorage) {
                const bool uniform = b.kind == Bound::kUniform;
                Range r;
                const uint64_t bytes = b.object != 0 ? b.range : 65536;
                if (bytes == 0 || !range(b.object != 0 ? Place{b.object, 0, b.offset} : Place{zeros_, 0, 0}, bytes, &r)) return failed("a buffer of nothing");
                if (r.offset % (uniform ? caps_.uniformAlign : caps_.storageAlign) != 0) return failed("a buffer at an offset this GPU does not bind one at");
                buffers[n] = {r.buffer, r.offset, std::min<uint64_t>(bytes, uniform ? limits_.maxUniformBufferRange : limits_.maxStorageBufferRange)};
            } else if (b.kind == Bound::kSampler) {
                const VkSampler* sampler = find(samplerOf_, b.object, "a sampler");
                if (sampler == nullptr) return false;
                images[n].sampler = *sampler;
            } else {
                const uint32_t v = viewOf(b);
                if (v == 0) return failed("a view that is not there");
                const View& view = viewOf_[v];
                images[n].imageView = view.view;
                images[n].imageLayout = b.kind == Bound::kInput ? VK_IMAGE_LAYOUT_GENERAL : layoutOf(view.is.image, b.kind == Bound::kImage);
                if (b.kind == Bound::kInput && ((view.is.usage & kUsedInput) == 0 || (inPass_[view.is.image] & kFetchedThere) == 0)) return failed("a colour read back that the pass does not draw");
            }
        }
        f_.UpdateDescriptorSets(device_, uint32_t(of.size()), writes, 0, nullptr);
        f_.CmdBindDescriptorSets(cb_, p.kernel ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, set, 1, &s, 0, nullptr);
        now.layout = l.layout;
        now.bounds = of;
        // (those after it are to be bound again only where their own layout is another)
    }
    return true;
}

// --- passes ----------------------------------------------------------------------------------------------------------------------------------------------

bool Driver::queriesFor(uint32_t more) {
    for (uint32_t n = uint32_t(counts_.size()), end = n + more; n < end;) {
        const uint32_t pool = n / kQueries, first = n % kQueries, some = std::min(kQueries - first, end - n);
        if (pool == queries_.size()) {
            VkQueryPoolCreateInfo c{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            c.queryType = VK_QUERY_TYPE_OCCLUSION, c.queryCount = kQueries;
            VkQueryPool q;
            if (!failed("a pool of counts", f_.CreateQueryPool(device_, &c, nullptr, &q))) return false;
            queries_.push_back(q);
        }
        f_.CmdResetQueryPool(cb_, queries_[pool], first, some);
        n += some;
    }
    return true;
}

bool Driver::playPass(Reader* r) {
    const PassRecord* p = r->as<PassRecord>();
    if (p == nullptr) return failed("a pass cut short");
    const Reader first = *r;
    // --- what its draws are given ---
    inPass_.clear();
    bool ok = true, torn = false, ended = false;
    uint32_t counted = 0;
    VkPipelineStageFlags reads = 0, writes = 0;
    VkAccessFlags readsAs = 0;
    while (!ended && r->step(&torn)) {
        if (r->record->op == Op::kEndPass) {
            ended = true;
            break;
        }
        const DrawRecord* d = r->record->op == Op::kDraw ? r->draw() : nullptr;
        if (d == nullptr) return failed("a pass with something else than draws in it");
        ok = ok && look(reinterpret_cast<const BoundRecord*>(d + 1), d->bounds);
        const Pipeline* pipeline = find(pipelineOf_, d->pipeline, "a pipeline");
        if (pipeline == nullptr || pipeline->kernel) return failed("a draw with no pipeline");
        for (const uint32_t of : {pipeline->state.vertex, pipeline->state.fragment}) {
            if (of == 0) continue;
            const Shader& s = shaderOf_[of];
            const VkPipelineStageFlags stage = s.stage == kVertex ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            if (s.uses.uniform != 0) reads |= stage, readsAs |= VK_ACCESS_UNIFORM_READ_BIT;
            if ((s.uses.constant | s.uses.device) != 0) reads |= stage, readsAs |= VK_ACCESS_SHADER_READ_BIT;
            if (s.uses.written != 0) writes |= stage;
        }
        if (d->vertexBuffers != 0) reads |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, readsAs |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        if (d->indexed != 0) reads |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, readsAs |= VK_ACCESS_INDEX_READ_BIT;
        if (d->indirect != 0) reads |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, readsAs |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        counted += d->counting != 0;
    }
    if (!ended) return failed(torn ? "a stream torn in a pass" : "a pass with no end");
    if (!ok) return false;

    // --- what it draws into ---
    if (p->width == 0 || p->height == 0 || p->width > limits_.maxFramebufferWidth || p->height > limits_.maxFramebufferHeight || p->samples > 8 || (p->samples & (p->samples - 1)) != 0 || (caps_.samples & p->samples) == 0) return failed("a pass of no size");
    PassKind kind;
    kind.targets.samples = p->samples;
    kind.targets.inputs = p->inputs & 0xff;
    uint32_t views[17] = {}, count = 0;
    VkClearValue clears[17] = {};
    struct Target {
        uint32_t view;
        bool depth, resolve;
        uint32_t color;
    } targets[17];
    auto add = [&](uint32_t id, bool depth, bool resolve, uint32_t color) {
        const View* v = find(viewOf_, id, "a view");
        if (v == nullptr) return false;
        const Image& i = imageOf_[v->is.image];
        if ((v->is.usage & kUsedTarget) == 0 || v->is.levels != 1 || (v->format.aspects != VK_IMAGE_ASPECT_COLOR_BIT) != depth || i.is.samples != (resolve ? 1 : p->samples) ||
            std::max(1u, i.is.width >> v->is.level) < p->width || std::max(1u, i.is.height >> v->is.level) < p->height) {
            return failed("an attachment that is none for this pass");
        }
        for (uint32_t n = 0; n < count; n++) {
            const ViewRecord& o = viewOf_[views[n]].is;
            if (o.image == v->is.image && o.level == v->is.level && o.layer == v->is.layer) return failed("an image drawn into twice at once");
        }
        inPass_[v->is.image] |= kDrawnThere;
        targets[count] = {id, depth, resolve, color};
        views[count++] = id;
        return true;
    };
    for (uint32_t c = 0; c < 8; c++) {
        const AttachmentRecord& a = p->color[c];
        if (a.view == 0) {
            kind.targets.inputs &= ~(1u << c);
            continue;
        }
        if (c >= limits_.maxColorAttachments) return failed("more colours at once than this GPU draws");
        if (uint32_t(a.load) > 2 || !add(a.view, false, false, c)) return failed("a colour of a pass");
        const View& v = viewOf_[a.view];
        kind.targets.color[c] = v.format.vk;
        if (v.format.alpha) kind.targets.alpha |= 1u << c;
        kind.load[c] = uint8_t(a.load), kind.store[c] = a.store != 0;
        if (kind.targets.inputs >> c & 1) inPass_[v.is.image] |= kFetchedThere;
        VkClearColorValue& clear = clears[count - 1].color;
        const uint32_t f = v.is.format;
        const bool uints = f == 13 || f == 23 || f == 33 || f == 53 || f == 63 || f == 73 || f == 103 || f == 113 || f == 123;
        const bool ints = f == 14 || f == 24 || f == 34 || f == 54 || f == 64 || f == 74 || f == 104 || f == 114 || f == 124;
        for (uint32_t k = 0; k < 4; k++) {
            const double given = v.format.alpha ? a.clear[3] : a.clear[k], to = (uints || ints) && std::isnan(given) ? 0 : given;   // (a float target takes any)
            if (uints) clear.uint32[k] = uint32_t(std::min(std::max(to, 0.0), 4294967295.0));
            else if (ints) clear.int32[k] = int32_t(std::min(std::max(to, -2147483648.0), 2147483647.0));
            else clear.float32[k] = float(to);
        }
    }
    for (uint32_t c = 0; c < 8; c++) {
        if (p->color[c].view == 0 || p->color[c].resolve == 0) continue;
        if (!add(p->color[c].resolve, false, true, c)) return false;
        if (viewOf_[p->color[c].resolve].format.vk != kind.targets.color[c] || p->samples == 1) return failed("a resolve into another format");
        kind.resolves |= 1u << c;
    }
    if (p->depth.view != 0) {
        if (uint32_t(p->depth.load) > 2 || uint32_t(p->stencilLoad) > 2 || !add(p->depth.view, true, false, 8)) return failed("a pass's depth");
        kind.targets.depth = viewOf_[p->depth.view].format.vk;
        kind.load[8] = uint8_t(p->depth.load), kind.store[8] = p->depth.store != 0;
        if (p->hasStencil) kind.load[9] = uint8_t(p->stencilLoad), kind.store[9] = p->stencilStore != 0;
        clears[count - 1].depthStencil = {p->depth.clear[0] > 0 ? float(std::min(p->depth.clear[0], 1.0)) : 0.0f, uint32_t(p->depth.clear[1]) & 0xff};
    }

    // --- the waits before it: what is read, then what is written ---
    for (const bool stored : {false, true}) {
        Reader again = first;
        while (again.step(&torn) && again.record->op == Op::kDraw) {
            const DrawRecord* d = again.draw();
            useImages(reinterpret_cast<const BoundRecord*>(d + 1), d->bounds, false, stored);
        }
    }
    for (uint32_t n = 0; n < count; n++) {
        const Target& t = targets[n];
        const ViewRecord& v = viewOf_[t.view].is;
        const uint32_t there = inPass_[v.image];
        const bool general = there != kDrawnThere && !t.resolve;
        if (general) kind.general |= t.depth ? 256 : 1u << t.color;
        const VkImageLayout layout = general ? VK_IMAGE_LAYOUT_GENERAL : t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkPipelineStageFlags stage = t.depth ? kDepthTests : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | (there & kFetchedThere ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0);
        const VkAccessFlags access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                             : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (there & kFetchedThere ? VK_ACCESS_INPUT_ATTACHMENT_READ_BIT : 0);
        use(imageOf_[v.image], v.level, 1, v.layer, 1, layout, stage, access);
    }
    useBuffers(reads, readsAs);
    if (writes != 0) useBuffers(writes, VK_ACCESS_SHADER_WRITE_BIT);
    barrier();
    if (!queriesFor(counted)) return false;

    const VkRenderPass pass = passFor(kind);
    const VkFramebuffer frame = pass != VK_NULL_HANDLE ? frameFor(pass, views, count, p->width, p->height) : VK_NULL_HANDLE;
    if (frame == VK_NULL_HANDLE) return false;
    VkRenderPassBeginInfo b{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    b.renderPass = pass, b.framebuffer = frame, b.renderArea = {{0, 0}, {p->width, p->height}};
    b.clearValueCount = count, b.pClearValues = clears;
    f_.CmdBeginRenderPass(cb_, &b, VK_SUBPASS_CONTENTS_INLINE);
    pipelineNow_ = VK_NULL_HANDLE;
    const Draws draws{*p, kind.targets, pass};
    Reader again = first;
    while (again.step(&torn) && again.record->op == Op::kDraw) ok = playDraw(again, draws) && ok;
    f_.CmdEndRenderPass(cb_);
    return ok;
}

bool Driver::playDraw(const Reader& r, const Draws& in) {
    const DrawRecord& d = *r.draw();
    const auto* bounds = reinterpret_cast<const BoundRecord*>(&d + 1);
    const auto* vertices = reinterpret_cast<const VertexBufferRecord*>(bounds + d.bounds);
    const auto* pushes = reinterpret_cast<const uint32_t*>(vertices + d.vertexBuffers);
    Pipeline& p = pipelineOf_[d.pipeline];
    if (p.state.samples != in.kind.samples) return failed("a draw of other samples than its pass");
    const VkPipeline pipeline = pipelineFor(p, in.kind, in.pass);
    if (pipeline == VK_NULL_HANDLE) return failed("a draw with a pipeline the driver refused");
    if (pipeline != pipelineNow_) f_.CmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineNow_ = pipeline);
    if (!bindSets(p, bounds, d.bounds)) return false;
    for (uint32_t n = 0; n < d.vertexBuffers; n++) {
        Range at;
        if (vertices[n].slot >= 31 || vertices[n].slot >= limits_.maxVertexInputBindings || !range(vertices[n].at, 0, &at) || at.offset % 4 != 0) return failed("a vertex buffer that is none");
        f_.CmdBindVertexBuffers(cb_, vertices[n].slot, 1, &at.buffer, &at.offset);
        slots_ |= 1u << vertices[n].slot;
    }
    for (const AttributeRecord& a : p.state.attributes) {
        if (a.format != 0 && (slots_ >> a.buffer & 1) == 0) return failed("a draw without its vertex buffer " + std::to_string(a.buffer));
    }
    if (d.pushes != 0) f_.CmdPushConstants(cb_, p.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * d.pushes, pushes);
    // Metal's y goes up and Vulkan's down: a viewport of a height below nothing turns it over
    const float* v = d.viewport;
    const float far = limits_.viewportBoundsRange[1];
    const bool seen = v[2] > 0 && v[2] <= float(limits_.maxViewportDimensions[0]) && v[3] > 0 && v[3] <= float(limits_.maxViewportDimensions[1]) && std::fabs(v[0]) <= far &&
                      std::fabs(v[0] + v[2]) <= far && std::fabs(v[1]) <= far && std::fabs(v[1] + v[3]) <= far && v[4] >= 0 && v[4] <= 1 && v[5] >= 0 && v[5] <= 1;
    if (!seen) return failed("a viewport this GPU has none of");
    const VkViewport view{d.viewport[0], d.viewport[1] + d.viewport[3], d.viewport[2], -d.viewport[3], d.viewport[4], d.viewport[5]};
    if (d.scissor.x > in.is.width || d.scissor.width > in.is.width - d.scissor.x || d.scissor.y > in.is.height || d.scissor.height > in.is.height - d.scissor.y) {
        return failed("a scissor outside its pass");
    }
    const VkRect2D scissor{{int32_t(d.scissor.x), int32_t(d.scissor.y)}, {d.scissor.width, d.scissor.height}};
    f_.CmdSetViewport(cb_, 0, 1, &view);
    f_.CmdSetScissor(cb_, 0, 1, &scissor);
    f_.CmdSetBlendConstants(cb_, d.blendColor);
    f_.CmdSetDepthBias(cb_, d.bias[0], caps_.features & kDepthBiasClamp ? d.bias[2] : 0, d.bias[1]);
    f_.CmdSetStencilReference(cb_, VK_STENCIL_FACE_FRONT_BIT, d.frontReference);
    f_.CmdSetStencilReference(cb_, VK_STENCIL_FACE_BACK_BIT, d.backReference);
    if (p.state.fragment != 0 && shaderOf_[p.state.fragment].uses.inputs != 0) {
        const VkMemoryBarrier drawn{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT};
        f_.CmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &drawn, 0, nullptr, 0, nullptr);
    }
    Range indices, arguments, counter;
    if (d.indexed != 0) {
        if ((d.indexed != 2 && d.indexed != 4) || !range(d.indices, d.indirect ? 0 : uint64_t(d.count) * d.indexed, &indices) || indices.offset % d.indexed != 0) return failed("indices that are none");
        f_.CmdBindIndexBuffer(cb_, indices.buffer, indices.offset, d.indexed == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    }
    if (d.indirect != 0 && (!range(d.arguments, d.indexed ? 20 : 16, &arguments) || arguments.offset % 4 != 0)) return failed("a draw's arguments that are none");
    const uint32_t query = uint32_t(counts_.size());
    if (d.counting != 0) {
        if (!range(d.counter, 8, &counter) || counter.offset % 8 != 0) return failed("a count that goes nowhere");
        counts_.push_back(Count{reinterpret_cast<uint64_t*>(counter.at), d.resets != 0});
        f_.CmdBeginQuery(cb_, queries_[query / kQueries], query % kQueries, d.counting == 2 && preciseCounts_ ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    }
    if (d.indirect != 0) {
        if (d.indexed) f_.CmdDrawIndexedIndirect(cb_, arguments.buffer, arguments.offset, 1, 20);
        else f_.CmdDrawIndirect(cb_, arguments.buffer, arguments.offset, 1, 16);
    } else if (d.indexed != 0) {
        f_.CmdDrawIndexed(cb_, d.count, d.instances, 0, d.baseVertex, d.baseInstance);
    } else {
        f_.CmdDraw(cb_, d.count, d.instances, d.first, d.baseInstance);
    }
    if (d.counting != 0) f_.CmdEndQuery(cb_, queries_[query / kQueries], query % kQueries);
    return true;
}

bool Driver::playDispatch(const Reader& r) {
    const DispatchRecord* d = r.dispatch();
    if (d == nullptr) return failed("a dispatch cut short");
    const auto* bounds = reinterpret_cast<const BoundRecord*>(d + 1);
    const Pipeline* p = find(pipelineOf_, d->pipeline, "a kernel's pipeline");
    if (p == nullptr || !p->kernel || p->whole == VK_NULL_HANDLE) return failed("a dispatch of a kernel the driver refused");
    inPass_.clear();
    if (!look(bounds, d->bounds) || !useImages(bounds, d->bounds, true, false) || !useImages(bounds, d->bounds, true, true)) return false;
    const ShaderUses& uses = shaderOf_[p->compute.shader].uses;
    VkAccessFlags access = (uses.uniform != 0 ? VK_ACCESS_UNIFORM_READ_BIT : 0) | (uses.constant | uses.device ? VK_ACCESS_SHADER_READ_BIT : 0);
    Range arguments;
    if (d->indirect != 0) {
        if (!range(d->arguments, 12, &arguments) || arguments.offset % 4 != 0) return failed("a dispatch's arguments that are none");
        useBuffers(VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    } else {
        for (uint32_t i = 0; i < 3; i++) {
            if (d->groups[i] > limits_.maxComputeWorkGroupCount[i]) return failed("a dispatch of " + std::to_string(d->groups[i]) + " groups, more than this GPU does at once");
        }
    }
    if (access != 0) useBuffers(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, access);
    if (uses.written != 0) useBuffers(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier();
    f_.CmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_COMPUTE, p->whole);
    if (!bindSets(*p, bounds, d->bounds)) return false;
    if (d->pushes != 0) f_.CmdPushConstants(cb_, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * d->pushes, bounds + d->bounds);
    if (d->indirect != 0) f_.CmdDispatchIndirect(cb_, arguments.buffer, arguments.offset);
    else f_.CmdDispatch(cb_, d->groups[0], d->groups[1], d->groups[2]);
    return true;
}

// --- the stream --------------------------------------------------------------------------------------------------------------------------------------------

bool Driver::playOne(Reader* r) {
    auto with = [&](auto* fields, auto&& go) { return fields != nullptr ? go(*fields) : failed("a record cut short"); };
    if (r->record->op <= Op::kLetGo) {
        const uint32_t* id = r->as<uint32_t>();   // (each of them begins with it)
        if (id == nullptr || *id == 0 || *id >= kOwn) return failed("a thing of no number a stream may give");
    }
    switch (r->record->op) {
    case Op::kShader:
        return with(r->as<ShaderRecord>(), [&](const ShaderRecord& s) {
            const ShaderRecord* whole = r->as<ShaderRecord>(4 * uint64_t(s.words));
            return whole != nullptr ? addShader(s, reinterpret_cast<const uint32_t*>(whole + 1)) : failed("a shader cut short");
        });
    case Op::kPipeline: return with(r->as<PipelineRecord>(), [&](const PipelineRecord& p) { return addPipeline(p); });
    case Op::kKernel: return with(r->as<KernelRecord>(), [&](const KernelRecord& k) { return addKernel(k); });
    case Op::kImage: return with(r->as<ImageRecord>(), [&](const ImageRecord& i) { return addImage(i); });
    case Op::kView: return with(r->as<ViewRecord>(), [&](const ViewRecord& v) { return addView(v); });
    case Op::kSampler: return with(r->as<SamplerRecord>(), [&](const SamplerRecord& s) { return addSampler(s); });
    case Op::kLetGo:
        return with(r->as<LetGo>(), [&](const LetGo& l) {
            const auto it = imageOf_.find(l.image);
            if (it == imageOf_.end()) return true;   // (one the driver had refused)
            dropImage(it->second);
            imageOf_.erase(it);
            return true;
        });
    case Op::kUpload: return with(r->as<RowsRecord>(), [&](const RowsRecord& c) { return playRows(c, true); });
    case Op::kDownload: return with(r->as<RowsRecord>(), [&](const RowsRecord& c) { return playRows(c, false); });
    case Op::kPass: return playPass(r);
    case Op::kDispatch: return playDispatch(*r);
    case Op::kCopy: return with(r->as<CopyRecord>(), [&](const CopyRecord& c) { return playCopy(c); });
    case Op::kFill: return with(r->as<FillRecord>(), [&](const FillRecord& f) { return playFill(f); });
    case Op::kBlit: return with(r->as<BlitRecord>(), [&](const BlitRecord& b) { return playBlit(b); });
    default: return failed("a record of kind " + std::to_string(uint32_t(r->record->op)));
    }
}

bool Driver::play(const std::vector<const Stream*>& streams, std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    why_.clear();
    if (stuck_) return *why = "the GPU stopped answering", false;
    VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bool ok = failed("the commands", f_.ResetCommandPool(device_, commands_, 0)) && failed("the commands", f_.BeginCommandBuffer(cb_, &b));
    if (ok) {
        for (auto& s : bound_) s.layout = VK_NULL_HANDLE;
        slots_ = 0;
        // (what one record gets wrong does not keep the others from being done: the image on the screen is made of all of them)
        for (const Stream* s : streams) {
            Reader r{s->words().data(), s->words().data() + s->words().size()};
            bool torn = false;
            while (r.step(&torn)) ok = playOne(&r) && ok;
            if (torn) ok = failed("a stream that is torn");
        }
        ok = finish() && ok;
    }
    if (!stuck_) cleanUp(), shareCompiled(false);
    if (!ok && why != nullptr) *why = why_;
    return ok;
}

bool Driver::finish() {
    // what was written is for the processor to see too
    if (buffers_.wrote != 0 || !after_.empty()) {
        useBuffers(VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        if (!after_.empty()) {
            from_ |= VK_PIPELINE_STAGE_TRANSFER_BIT, to_ |= VK_PIPELINE_STAGE_HOST_BIT;
            memoryBarrier_.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT, memoryBarrier_.dstAccessMask |= VK_ACCESS_HOST_READ_BIT;
        }
    }
    barrier();
    if (!failed("the commands", f_.EndCommandBuffer(cb_))) return false;
    VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    s.commandBufferCount = 1, s.pCommandBuffers = &cb_;
    if (!failed("the queue", f_.QueueSubmit(queue_, 1, &s, fence_))) return false;
    // (a phone's kernel resets a GPU that hangs within a second or two, and then this returns; who draws waits meanwhile)
    const VkResult r = f_.WaitForFences(device_, 1, &fence_, VK_TRUE, kPatience);
    if (r == VK_TIMEOUT) return stuck_ = true, failed("the GPU has not answered for 5 s");
    f_.ResetFences(device_, 1, &fence_);
    if (!failed("the GPU", r)) return false;
    for (const Row& row : after_) {
        for (uint32_t y = 0; y < row.rows; y++) memcpy(row.to + y * row.toPitch, row.from + y * row.fromPitch, size_t(row.bytes));
    }
    for (uint32_t n = 0; n < counts_.size(); n++) {
        uint64_t passed = 0;
        f_.GetQueryPoolResults(device_, queries_[n / kQueries], n % kQueries, 1, sizeof passed, &passed, sizeof passed, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        *counts_[n].at = (counts_[n].resets ? 0 : *counts_[n].at) + passed;
    }
    return true;
}

void Driver::cleanUp() {
    for (const VkFramebuffer f : goneFrames_) f_.DestroyFramebuffer(device_, f, nullptr);
    for (const VkImageView v : goneViews_) f_.DestroyImageView(device_, v, nullptr);
    for (Image& i : goneImages_) {
        f_.DestroyImage(device_, i.image, nullptr);
        images_[i.heap].give(i.room);
    }
    goneFrames_.clear(), goneViews_.clear(), goneImages_.clear();
    for (const Heap::Room& r : scratch_) shared_.give(r);
    scratch_.clear(), after_.clear(), counts_.clear();
    for (size_t n = 0; n < pools_.size() && n <= pool_; n++) f_.ResetDescriptorPool(device_, pools_[n], 0);
    pool_ = 0;
    imageBarriers_.clear();
    from_ = to_ = 0;
    memoryBarrier_ = {};
}

}  // namespace arcturus::engine::vulkan

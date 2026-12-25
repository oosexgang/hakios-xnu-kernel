// SPDX-License-Identifier: MIT
#include "vulkan/device.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "core/refusal.hpp"
#include "cpu/cpu.hpp"
#include "vulkan/recorder.hpp"

namespace arcturus::engine::vulkan {

using refusal::n;
using refusal::refuse;

namespace {

uint64_t hashOf(const void* data, size_t bytes, uint64_t h = 0x9e3779b97f4a7c15) {
    const auto* at = static_cast<const uint8_t*>(data);
    for (; bytes >= 8; at += 8, bytes -= 8) {
        uint64_t v;
        memcpy(&v, at, 8);
        h = (h ^ v) * 0xff51afd7ed558ccd;
        h ^= h >> 32;
    }
    for (; bytes != 0; at++, bytes--) h = (h ^ *at) * 0x100000001b3;
    return h;
}

// (a few bytes from all over a program: those that agree in them are compared whole)
uint64_t fingerprint(const Kernel& k, const ShaderOptions& o) {
    uint64_t h = hashOf(&o, sizeof o, k.numWords);
    const uint32_t step = std::max(1u, k.numWords / 32);
    for (uint32_t i = 0; i < k.numWords; i += step) h = (h ^ k.words[i]) * 0xff51afd7ed558ccd, h ^= h >> 29;
    return h;
}

}  // namespace

// --- images ---------------------------------------------------------------------------------------------------------------------

Image::Image(Device& device, const Texture& t, uint32_t id, uint32_t usage)
    : device_(device), buffer_(t.buffer()), id_(id), slices_(t.slices()), sliceBytes_(t.sliceBytes()), surface_(t.surface() != 0), overBuffer_(t.overBufferRows()) {
    const bool deep = t.type() == TextureType::k3D;
    record_ = ImageRecord{id, uint32_t(t.type()), uint32_t(t.format()), t.width(), t.height(), deep ? t.depth() : 1, t.levels(), deep ? 1 : slices_, t.samples(), usage};
    for (uint32_t l = 0; l < t.levels(); l++) levels_.push_back(t.level(l));
    if (t.info().stencil) stencil_ = true, stencilAt_ = t.stencilOffset(), stencilPitch_ = t.stencilPitch();
    const uint64_t offset = t.gpuAddress() - buffer_->gpuAddress();
    if (surface_ || !device.place(*buffer_, offset, &rows_)) {
        rows_ = Place{0, 0, uint64_t(uintptr_t(t.contents()))};
        if (!device.link_->sharesAddresses()) {
            uint64_t bytes = 0;
            for (const TextureLevel& l : levels_) bytes = std::max(bytes, l.offset + uint64_t(l.pitch) * ((l.height + t.info().blockH - 1) / t.info().blockH));
            theirs_ = static_cast<uint8_t*>(t.contents());
            uint32_t memory = 0;
            apart_ = static_cast<uint8_t*>(device.link_->allocate(bytes + (slices_ - 1) * sliceBytes_, &memory));
            rows_ = Place{memory, 0, 0};
        }
    }
    parts_.resize(size_t(t.levels()) * slices_);
    if (t.samples() == 1) {
        for (uint32_t l = 0; l < t.levels(); l++) {
            for (uint32_t s = 0; s < slices_; s++) parts_[part(l, s)].rects.push_back(whole(l));
        }
    }
}
Image::~Image() {
    device_.letGo(id_);
    if (apart_ != nullptr) device_.link_->release(rows_.memory);
}

void Image::bring(uint32_t level, uint32_t slice, bool in) const {
    const TextureLevel& l = levels_[level];
    const FormatInfo& f = *formatInfo(PixelFormat(record_.format));
    const uint64_t at = l.offset + slice * sliceBytes_, row = uint64_t((l.width + f.blockW - 1) / f.blockW) * f.bytesPerPixel;
    const uint32_t rows = (l.height + f.blockH - 1) / f.blockH;
    const uint8_t* from = (in ? theirs_ : apart_) + at;
    uint8_t* to = (in ? apart_ : theirs_) + at;
    for (uint32_t y = 0; y < rows; y++) memcpy(to + y * uint64_t(l.pitch), from + y * uint64_t(l.pitch), size_t(row));
}

void Image::copy(Stream* s, Op op, uint32_t level, uint32_t slice, const Rect& r) const {
    const TextureLevel& l = levels_[level];
    const FormatInfo& f = *formatInfo(PixelFormat(record_.format));
    RowsRecord c{};
    c.image = id_, c.level = level, c.layers = 1, c.depth = 1;
    (is3d() ? c.z : c.layer) = slice;
    c.at = r;
    c.memory = rows_;
    c.memory.offset += l.offset + slice * sliceBytes_ + r.y / f.blockH * l.pitch + uint64_t(r.x / f.blockW) * f.bytesPerPixel;
    c.rowBytes = l.pitch;
    c.imageBytes = sliceBytes_;
    s->add(op, c);
    if (!stencil_) return;
    c.plane = 1;
    c.memory.offset = rows_.offset + stencilAt_ + r.y * stencilPitch_ + r.x;
    c.rowBytes = stencilPitch_;
    s->add(op, c);
}

std::shared_ptr<Image> Device::image(const Texture& t, uint32_t usage, std::string* why) {
    const Texture& root = t.root();
    if (root.contents() == nullptr) return refuse(why, "a texture whose memory is mapped nowhere in this process"), nullptr;
    if (root.viewedAnew()) usage |= kUsedAnew;
    if ((usage & kUsedStorage || root.usage() & kTextureUsageWrite) && turned(root.format())) usage |= kUsedAnew;
    {
        std::lock_guard<std::mutex> g(lock_);
        if (root.twin() != nullptr) {
            auto i = std::static_pointer_cast<Image>(root.twin());
            if ((usage & ~i->record_.usage) != 0) {
                i->record_.usage |= usage;
                things_.add(Op::kImage, i->record_);
            }
            return i;
        }
    }
    // (what Metal was told the texture is for, so that it is made once)
    if (root.usage() & kTextureUsageRead) usage |= kUsedSampled;
    if (root.usage() & kTextureUsageWrite) usage |= kUsedStorage;
    if (root.usage() & kTextureUsageRenderTarget) usage |= kUsedTarget;
    uint32_t id;
    {
        std::lock_guard<std::mutex> g(lock_);
        id = next_++;
    }
    auto made = std::make_shared<Image>(*this, root, id, usage);
    if (made->rows_.memory == 0 && !link_->sharesAddresses()) return refuse(why, "no memory for a copy of a surface's rows"), nullptr;
    std::lock_guard<std::mutex> g(lock_);
    things_.add(Op::kImage, made->record_);
    // (two threads may meet a texture at once: the first one's stays, the other's goes with this pointer)
    if (root.twin() == nullptr) root.twin() = made;
    return std::static_pointer_cast<Image>(root.twin());
}

uint32_t Device::view(Image& i, ViewRecord v) {
    std::lock_guard<std::mutex> g(lock_);
    v.id = 0, v.image = i.id_;
    for (const Image::Seen& s : i.views_) {
        if (memcmp(&s.view, &v, sizeof v) == 0) return s.id;
    }
    const uint32_t id = next_++;
    i.views_.push_back({v, id});
    v.id = id;
    things_.add(Op::kView, v);
    return id;
}

// --- the rest of what a draw names ------------------------------------------------------------------------------------------------

uint32_t Device::sampler(const SamplerDesc& d) {
    std::lock_guard<std::mutex> g(lock_);
    for (const SamplerKey& k : samplers_) {
        const SamplerDesc& o = k.desc;
        if (o.minFilter == d.minFilter && o.magFilter == d.magFilter && o.mipFilter == d.mipFilter && o.sAddress == d.sAddress && o.tAddress == d.tAddress &&
            o.rAddress == d.rAddress && o.normalizedCoordinates == d.normalizedCoordinates && o.lodMinClamp == d.lodMinClamp && o.lodMaxClamp == d.lodMaxClamp &&
            o.maxAnisotropy == d.maxAnisotropy && o.compareFunction == d.compareFunction && o.borderColor == d.borderColor) {
            return k.id;
        }
    }
    const uint32_t id = next_++;
    samplers_.push_back({d, id});
    things_.add(Op::kSampler, SamplerRecord{id, d.minFilter, d.magFilter, d.mipFilter, d.sAddress, d.tAddress, d.rAddress, d.normalizedCoordinates ? 0u : 1u,
                                            d.lodMinClamp, d.lodMaxClamp, d.maxAnisotropy, d.compareFunction, d.borderColor, 0});
    return id;
}

const Shader* Device::shader(const Kernel& k, const ShaderOptions& o, std::string* why) {
    const uint64_t key = fingerprint(k, o);
    auto find = [&]() -> Program* {
        const auto [from, to] = programs_.equal_range(key);
        for (auto it = from; it != to; ++it) {
            Program& p = *it->second;
            if (p.words.size() == k.numWords && memcmp(&p.options, &o, sizeof o) == 0 && memcmp(p.words.data(), k.words, 4 * size_t(k.numWords)) == 0) return &p;
        }
        return nullptr;
    };
    Program* known;
    {
        std::lock_guard<std::mutex> g(lock_);
        known = find();
    }
    if (known == nullptr) {
        auto p = std::make_unique<Program>();
        p->words.assign(k.words, k.words + k.numWords);
        p->options = o;
        std::vector<uint32_t> spirv;
        const std::string name = k.name != nullptr ? k.name : "a stage";
        const uint32_t as = o.stage == kVertex ? cpu::kRunsAsVertex : o.stage == kFragment ? cpu::kRunsAsFragment : cpu::kRunsAsKernel;
        if (!cpu::isProgram(k)) p->refused = name + " was compiled for a GPU of another kind";
        else if (!cpu::verify(k.words, k.numWords, &p->refused)) p->refused = name + ": " + p->refused;
        else if ((cpu::runsAs(k.words) & as) == 0) p->refused = name + " is a program that cannot run as " + (o.stage == kVertex ? "a vertex stage" : o.stage == kFragment ? "a fragment stage" : "a kernel");
        else if (toSpirv(k, o, &spirv, &p->shader.uses, &p->refused)) {
            // (what has no bit in Caps::has: Vulkan 1.1 itself)
            if (const uint32_t missing = p->shader.uses.needs & ~caps().has) {
                static const char* const kNames[] = {"SIMD-groups of 32 lanes or fewer", "the draw's parameters", "blending with two sources", "shading by the sample", "clip distances",
                                                     "reads of an image of any format", "writes to an image of any format", "a primitive's number", "arrays of cubes",
                                                     "writes to memory from a draw's stages", "images of the less common formats to write to", "SIMD-groups in a fragment stage",
                                                     "SIMD-groups in a vertex stage", "SIMD-groups of 32 lanes or fewer in a draw", "", "", "SIMD-groups", "votes of a SIMD-group",
                                                     "sums of a SIMD-group", "ballots of a SIMD-group", "shuffles of a SIMD-group", "shuffles of a SIMD-group", "sums of a part of a SIMD-group",
                                                     "quads of a SIMD-group", "", "", "", "", "", "", "", ""};
                static_assert(std::size(kNames) == 32);
                p->refused = name + " needs what this GPU's driver does not do: " + kNames[__builtin_ctz(missing)];
            }
        }
        std::lock_guard<std::mutex> g(lock_);
        if ((known = find()) == nullptr) {
            if (p->refused.empty()) {
                p->shader.id = next_++;
                ShaderRecord r{};
                r.id = p->shader.id, r.stage = o.stage, r.words = uint32_t(spirv.size());
                static_assert(sizeof r.uses == sizeof p->shader.uses);
                memcpy(r.uses, &p->shader.uses, sizeof r.uses);
                things_.add(Op::kShader, r, spirv.data(), 4 * spirv.size());
            }
            known = p.get();
            programs_.emplace(key, std::move(p));
        }
    }
    if (!known->refused.empty()) return refuse(why, known->refused), nullptr;
    return &known->shader;
}

uint32_t Device::pipeline(const PipelineState& s) {
    const uint64_t key = hashOf(&s, sizeof s);
    std::lock_guard<std::mutex> g(lock_);
    const auto [from, to] = pipelines_.equal_range(key);
    for (auto it = from; it != to; ++it) {
        if (memcmp(&it->second.first, &s, sizeof s) == 0) return it->second.second;
    }
    const uint32_t id = next_++;
    pipelines_.emplace(key, std::make_pair(s, id));
    things_.add(Op::kPipeline, PipelineRecord{id, 0, s});
    return id;
}

uint32_t Device::kernel(uint32_t shader, const uint32_t local[3]) {
    std::lock_guard<std::mutex> g(lock_);
    for (const KernelRecord& k : kernels_) {
        if (k.shader == shader && memcmp(k.local, local, sizeof k.local) == 0) return k.id;
    }
    kernels_.push_back(KernelRecord{next_++, shader, {local[0], local[1], local[2]}, 0});
    things_.add(Op::kKernel, kernels_.back());
    return kernels_.back().id;
}

// --- memory ------------------------------------------------------------------------------------------------------------------------

void* Device::allocate(uint64_t bytes) {
    uint32_t id = 0;
    void* at = link_->allocate(bytes, &id);
    if (at == nullptr) return nullptr;
    std::lock_guard<std::mutex> g(lock_);
    memory_[at] = id;
    return at;
}
void Device::release(void* at, uint64_t) {
    uint32_t id;
    {
        std::lock_guard<std::mutex> g(lock_);
        const auto it = memory_.find(at);
        if (it == memory_.end()) return;
        id = it->second;
        memory_.erase(it);
    }
    link_->release(id);
}
bool Device::place(const Buffer& b, uint64_t offset, Place* p) {
    std::lock_guard<std::mutex> g(lock_);
    const auto it = memory_.find(b.contents());
    if (it == memory_.end()) return false;
    *p = Place{it->second, 0, offset};
    return true;
}
Device::Slab Device::newSlab() {
    {
        std::lock_guard<std::mutex> g(lock_);
        if (!spare_.empty()) {
            const Slab s = spare_.back();
            spare_.pop_back();
            return s;
        }
    }
    Slab s;
    s.at = static_cast<uint8_t*>(link_->allocate(kSlab, &s.memory));
    return s;
}
void Device::giveBack(std::vector<Slab>& slabs) {
    std::lock_guard<std::mutex> g(lock_);
    spare_.insert(spare_.end(), slabs.begin(), slabs.end());
    slabs.clear();
}

// --- work ----------------------------------------------------------------------------------------------------------------------------

void Device::letGo(uint32_t image) {
    std::lock_guard<std::mutex> g(lock_);
    things_.add(Op::kLetGo, LetGo{image, 0});
}

bool Device::playNow(std::vector<const Stream*> streams, std::string* why) {
    std::lock_guard<std::mutex> p(playing_);
    Stream things;
    {
        std::lock_guard<std::mutex> g(lock_);
        std::swap(things, things_);
    }
    streams.insert(streams.begin(), &things);
    return link_->play(streams, why);
}

bool Device::play(const std::vector<Touched>& touched, const Stream& work, std::string* why) {
    Stream opening, closing;
    {
        std::lock_guard<std::mutex> g(lock_);
        for (const Touched& t : touched) {
            Image& i = *t.image;
            for (uint32_t l = 0; l < i.levels(); l++) {
                for (uint32_t s = 0; s < i.slices(); s++) {
                    const uint8_t how = t.parts[i.part(l, s)];
                    if (how == 0) continue;
                    Image::Part& p = i.parts_[i.part(l, s)];
                    if (how & kWanted) {
                        if (i.apart()) i.bring(l, s, true);
                        if (i.shared()) i.copy(&opening, Op::kUpload, l, s, i.whole(l));
                        else for (const Rect& r : p.rects) i.copy(&opening, Op::kUpload, l, s, r);
                    }
                    p.rects.clear();
                    if ((how & kWritten) == 0) continue;
                    if (i.shared()) i.copy(&closing, Op::kDownload, l, s, i.whole(l));
                    else p.imageNewer = true;
                }
            }
        }
    }
    if (!playNow({&opening, &work, &closing}, why)) return false;
    for (const Touched& t : touched) {
        const Image& i = *t.image;
        for (uint32_t l = 0; i.apart() && l < i.levels(); l++) {
            for (uint32_t s = 0; s < i.slices(); s++) {
                if (t.parts[i.part(l, s)] & kWritten) i.bring(l, s, false);
            }
        }
    }
    return true;
}

void Device::textureRead(const Texture& root, uint32_t level, uint32_t slice, uint32_t slices) {
    Stream s;
    std::shared_ptr<Image> i;
    {
        std::lock_guard<std::mutex> g(lock_);
        i = std::static_pointer_cast<Image>(root.twin());
        if (i == nullptr) return;
        for (uint32_t z = slice; z < slice + slices && z < i->slices(); z++) {
            Image::Part& p = i->parts_[i->part(level, z)];
            if (!p.imageNewer) continue;
            for (const Rect& r : p.rects) i->copy(&s, Op::kUpload, level, z, r);
            i->copy(&s, Op::kDownload, level, z, i->whole(level));
            p.imageNewer = false;
            p.rects.clear();
        }
    }
    std::string why;
    if (s.size() != 0 && !playNow({&s}, &why)) std::fprintf(stderr, "arcturus: a texture's rows did not come back from the GPU: %s\n", why.c_str());
}

void Device::textureWritten(const Texture& root, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t slice, uint32_t slices) {
    std::lock_guard<std::mutex> g(lock_);
    const auto i = std::static_pointer_cast<Image>(root.twin());
    if (i == nullptr) return;
    const Rect r{x, y, w, h};
    for (uint32_t z = slice; z < slice + slices && z < i->slices(); z++) {
        Image::Part& p = i->parts_[i->part(level, z)];
        auto covers = [](const Rect& a, const Rect& b) { return a.x <= b.x && a.y <= b.y && a.x + a.width >= b.x + b.width && a.y + a.height >= b.y + b.height; };
        if (std::any_of(p.rects.begin(), p.rects.end(), [&](const Rect& o) { return covers(o, r); })) continue;
        p.rects.erase(std::remove_if(p.rects.begin(), p.rects.end(), [&](const Rect& o) { return covers(r, o); }), p.rects.end());
        // (many small ones become the one around them, which holds nothing older as long as the rows are all as new)
        constexpr size_t kMany = 16;
        if (p.rects.size() < kMany || p.imageNewer) {
            p.rects.push_back(r);
            continue;
        }
        Rect all = r;
        for (const Rect& o : p.rects) {
            const uint32_t x1 = std::max(all.x + all.width, o.x + o.width), y1 = std::max(all.y + all.height, o.y + o.height);
            all.x = std::min(all.x, o.x), all.y = std::min(all.y, o.y);
            all.width = x1 - all.x, all.height = y1 - all.y;
        }
        p.rects.assign(1, all);
    }
}

Device::Device(std::unique_ptr<Link> link) : link_(std::move(link)) {}
Device::~Device() {
    stop();
    for (const Slab& s : spare_) link_->release(s.memory);
}
std::shared_ptr<engine::Recorder> Device::newRecorder() { return std::make_shared<Recorder>(*this); }

std::unique_ptr<Transport> openDevice(std::unique_ptr<Link> link) {
    if (link == nullptr) return nullptr;
    return std::make_unique<Device>(std::move(link));
}

}  // namespace arcturus::engine::vulkan

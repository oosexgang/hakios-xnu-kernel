// SPDX-License-Identifier: MIT
#include "vulkan/recorder.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "core/job_checks.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"

namespace arcturus::engine::vulkan {

using refusal::n;
using refusal::refuse;

namespace {

constexpr uint32_t kStagePushes = 16;   // the words of push constants a stage may have: two of them are the 128 bytes every device has
constexpr uint8_t kPlain[4] = {2, 3, 4, 5};

const char* nameOf(const Kernel& k) { return k.name != nullptr ? k.name : "a stage"; }

uint32_t typeOf(const KernelTexture& t) {
    switch (t.dim) {
    case kTexDim1D: return uint32_t(t.isArray ? TextureType::k1DArray : TextureType::k1D);
    case kTexDim3D: return uint32_t(TextureType::k3D);
    case kTexDimCube: return uint32_t(t.isArray ? TextureType::kCubeArray : TextureType::kCube);
    case kTexDimMS: return uint32_t(TextureType::k2DMultisample);
    default: return uint32_t(t.isArray ? TextureType::k2DArray : TextureType::k2D);
    }
}

KernelElement elementOf(VertexFormat f) {
    switch (f) {
    case VertexFormat::kUChar: case VertexFormat::kUChar2: case VertexFormat::kUChar3: case VertexFormat::kUChar4:
    case VertexFormat::kUShort: case VertexFormat::kUShort2: case VertexFormat::kUShort3: case VertexFormat::kUShort4:
    case VertexFormat::kUInt: case VertexFormat::kUInt2: case VertexFormat::kUInt3: case VertexFormat::kUInt4: return kElemUint;
    case VertexFormat::kChar: case VertexFormat::kChar2: case VertexFormat::kChar3: case VertexFormat::kChar4:
    case VertexFormat::kShort: case VertexFormat::kShort2: case VertexFormat::kShort3: case VertexFormat::kShort4:
    case VertexFormat::kInt: case VertexFormat::kInt2: case VertexFormat::kInt3: case VertexFormat::kInt4: return kElemInt;
    default: return kElemFloat;
    }
}

// a storage image's format in SPIR-V's numbers, for a device that has to be told; 0 where there is none
uint8_t imageFormatOf(PixelFormat f) {
    switch (f) {
    case PixelFormat::kRGBA32Float: return 1;
    case PixelFormat::kRGBA16Float: return 2;
    case PixelFormat::kR32Float: return 3;
    case PixelFormat::kRGBA8Unorm: return 4;
    case PixelFormat::kRGBA8Snorm: return 5;
    case PixelFormat::kRG32Float: return 6;
    case PixelFormat::kRG16Float: return 7;
    case PixelFormat::kRG11B10Float: return 8;
    case PixelFormat::kR16Float: return 9;
    case PixelFormat::kRGBA16Unorm: return 10;
    case PixelFormat::kRGB10A2Unorm: return 11;
    case PixelFormat::kRG16Unorm: return 12;
    case PixelFormat::kRG8Unorm: return 13;
    case PixelFormat::kR16Unorm: return 14;
    case PixelFormat::kR8Unorm: return 15;
    case PixelFormat::kRGBA16Snorm: return 16;
    case PixelFormat::kRG16Snorm: return 17;
    case PixelFormat::kRG8Snorm: return 18;
    case PixelFormat::kR16Snorm: return 19;
    case PixelFormat::kR8Snorm: return 20;
    case PixelFormat::kRGBA32Sint: return 21;
    case PixelFormat::kRGBA16Sint: return 22;
    case PixelFormat::kRGBA8Sint: return 23;
    case PixelFormat::kR32Sint: return 24;
    case PixelFormat::kRG32Sint: return 25;
    case PixelFormat::kRG16Sint: return 26;
    case PixelFormat::kRG8Sint: return 27;
    case PixelFormat::kR16Sint: return 28;
    case PixelFormat::kR8Sint: return 29;
    case PixelFormat::kRGBA32Uint: return 30;
    case PixelFormat::kRGBA16Uint: return 31;
    case PixelFormat::kRGBA8Uint: return 32;
    case PixelFormat::kR32Uint: return 33;
    case PixelFormat::kRG32Uint: return 35;
    case PixelFormat::kRG16Uint: return 36;
    case PixelFormat::kRG8Uint: return 37;
    case PixelFormat::kR16Uint: return 38;
    case PixelFormat::kR8Uint: return 39;
    default: return 0;
    }
}

BlendRecord blendOf(const ColorBlend& b, bool written) {
    BlendRecord r{};
    r.writeMask = written ? b.writeMask : 0;
    r.srcRgb = r.srcAlpha = 1;
    if (!b.enabled || !written) return r;
    r.enabled = 1;
    r.rgbOp = b.rgbOp, r.alphaOp = b.alphaOp;
    r.srcRgb = b.srcRgb, r.dstRgb = b.dstRgb, r.srcAlpha = b.srcAlpha, r.dstAlpha = b.dstAlpha;
    return r;
}
StencilRecord stencilOf(const StencilFace& f) { return {f.compare, f.stencilFail, f.depthFail, f.pass, f.readMask, f.writeMask}; }

}  // namespace

// --- images as they are used -----------------------------------------------------------------------------------------------------------

Device::Touched& Recorder::touched(const std::shared_ptr<Image>& i) {
    const auto [at, isNew] = touchedAt_.try_emplace(i.get(), touched_.size());
    if (isNew) touched_.push_back(Device::Touched{i, std::vector<uint8_t>(size_t(i->levels()) * i->slices()), serial_});
    return touched_[at->second];
}

void Recorder::touch(const std::shared_ptr<Image>& i, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices, uint8_t how) {
    Device::Touched& t = touched(i);
    const bool rowsMoved = i->overBuffer() && serial_ != 0 && (t.serial != serial_ || t.parts[i->part(level, slice)] == 0);
    if (rowsMoved && (how & Device::kWanted)) endPass();
    for (uint32_t l = level; l < std::min(level + levels, i->levels()); l++) {
        for (uint32_t s = slice; s < std::min(slice + slices, i->slices()); s++) {
            const uint32_t part = i->part(l, s);
            uint8_t& known = t.parts[part];
            if (rowsMoved && (how & Device::kWanted)) {
                // (a buffer's rows, and somebody may have written the buffer since they were read)
                i->copy(&stream_, Op::kUpload, l, s, i->whole(l));
                known |= Device::kReplaced;
            }
            if (known == 0) known = Device::kTouched | (how & (Device::kWanted | Device::kReplaced));
            if ((how & Device::kWritten) == 0) continue;
            known |= Device::kWritten;
            if (i->overBuffer()) unshown_.emplace_back(i, part);
        }
    }
    t.serial = serial_;
}

void Recorder::showRows() {
    if (unshown_.empty()) return;
    for (const auto& [i, part] : unshown_) i->copy(&stream_, Op::kDownload, part / i->slices(), part % i->slices(), i->whole(part / i->slices()));
    unshown_.clear();
}

bool Recorder::placeOf(const Buffer& b, uint64_t offset, Place* p, std::string* why) {
    return device_.place(b, offset, p) || refuse(why, "a buffer over memory that is not this device's own (an IOSurface's)");
}

// --- a pass -------------------------------------------------------------------------------------------------------------------------------

Recorder::PassKey Recorder::keyOf(const RenderPass& pass) {
    PassKey k;
    uint32_t at = 0;
    auto add = [&](const Texture* t, uint32_t level, uint32_t slice) {
        if (t != nullptr) k.texture[at] = t->resourceId(), k.level[at] = level, k.slice[at] = slice;
        at++;
    };
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        add(a.texture, a.level, a.slice);
        add(a.resolve, a.resolveLevel, 0);
    }
    add(pass.depth, pass.depthLevel, pass.depthSlice);
    add(pass.stencil, 0, 0);
    return k;
}
bool Recorder::clears(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear) return true;
    }
    return (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) || (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
}

bool Recorder::begin(const RenderPass& pass, uint32_t inputs, std::string* why) {
    endPass();
    PassRecord p{};
    const std::pair<uint32_t, uint32_t> window = render::windowOf(pass);
    p.width = window.first, p.height = window.second, p.samples = 1, p.inputs = inputs;
    struct Used {
        std::shared_ptr<Image> image;
        uint32_t level, slice;
        uint8_t how;
    };
    std::vector<Used> used;
    auto attach = [&](const Texture& t, uint32_t level, uint32_t slice, bool unread, uint32_t usage, uint32_t* id) {
        const std::shared_ptr<Image> i = device_.image(t, kUsedTarget | usage, why);
        if (i == nullptr) return false;
        const uint32_t l = t.rootLevel() + level, s = t.rootSlice() + slice;
        ViewRecord v{};
        v.type = uint32_t(t.samples() > 1 ? TextureType::k2DMultisample : TextureType::k2D);
        v.format = uint32_t(t.format());
        memcpy(v.swizzle, kPlain, 4);
        v.level = l, v.levels = 1, v.layer = s, v.layers = 1, v.usage = kUsedTarget | usage;
        *id = device_.view(*i, v);
        const TextureLevel L = t.level(level);
        const bool all = L.width == p.width && L.height == p.height;
        used.push_back({i, l, s, uint8_t((unread && all ? Device::kReplaced : Device::kWanted) | Device::kWritten)});
        return true;
    };
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        targets_[i] = 0;
        if (a.texture == nullptr) continue;
        AttachmentRecord& r = p.color[i];
        if (!attach(*a.texture, a.level, a.slice, a.load != LoadAction::kLoad, inputs >> i & 1 ? kUsedInput : 0, &r.view)) return false;
        targets_[i] = r.view;
        p.samples = a.texture->samples();
        r.load = Load(uint32_t(a.load)), r.store = a.store == StoreAction::kStore;
        for (uint32_t c = 0; c < 4; c++) {
            if (a.load == LoadAction::kClear && !std::isfinite(a.clearColor[c])) return refuse(why, "a clear colour with a non-finite channel");
            r.clear[c] = a.clearColor[c];
        }
        if (a.resolve != nullptr && !attach(*a.resolve, a.resolveLevel, 0, true, 0, &r.resolve)) return false;
    }
    if (pass.depth != nullptr) {
        const Texture& t = *pass.depth;
        // (a stencil that is there and not attached stays what it is)
        const bool aside = t.info().stencil && pass.stencil == nullptr;
        const bool unread = pass.depthLoad != LoadAction::kLoad && !aside && (pass.stencil == nullptr || pass.stencilLoad != LoadAction::kLoad);
        if (!attach(t, pass.depthLevel, pass.depthSlice, unread, 0, &p.depth.view)) return false;
        p.samples = t.samples();
        p.depth.load = Load(uint32_t(pass.depthLoad)), p.depth.store = pass.depthStore == StoreAction::kStore;
        p.depth.clear[0] = pass.clearDepth, p.depth.clear[1] = pass.clearStencil;
        p.hasStencil = t.info().stencil;
        p.stencilLoad = aside ? Load::kLoad : Load(uint32_t(pass.stencilLoad));
        p.stencilStore = aside || pass.stencilStore == StoreAction::kStore;
    }
    if ((device_.caps().samples & p.samples) == 0) return refuse(why, "a pass of " + n(p.samples) + " samples a pixel, which this GPU has not");
    const PassKey key = keyOf(pass);
    if (hasPass_ && key == key_) {
        // the same attachments again: the last pass was not their last, whatever it said of keeping them
        PassRecord& last = *stream_.at<PassRecord>(passAt_);
        for (uint32_t i = 0; i < 8; i++) {
            if (p.color[i].load == Load::kLoad) last.color[i].store = 1;
        }
        if (p.depth.load == Load::kLoad) last.depth.store = 1;
        if (p.stencilLoad == Load::kLoad) last.stencilStore = 1;
    }
    for (const Used& u : used) touch(u.image, u.level, 1, u.slice, 1, u.how);
    key_ = key;
    passAt_ = stream_.size();
    stream_.add(Op::kPass, p);
    open_ = hasPass_ = true;
    stores_ = false;
    return true;
}

void Recorder::endPass() {
    if (!open_) return;
    open_ = false;
    stream_.add(Op::kEndPass);
    if (stores_) serial_++;
    showRows();
}
void Recorder::barrier() {
    if (open_ && stores_) endPass();
}

bool Recorder::clear(const RenderPass& pass, std::string* why) {
    if (!render::checkTarget(pass, why) || !begin(pass, 0, why)) return false;
    endPass();
    return true;
}

// --- what a stage reads -----------------------------------------------------------------------------------------------------------------------

bool Recorder::bindBuffer(const Kernel& k, const Bindings& b, uint32_t slot, Bound kind, uint32_t set, uint32_t binding, std::string* why) {
    BoundRecord r{kind, uint16_t(set), uint16_t(binding), 0, 0, 0, 0};
    const Binding x = slot < b.buffers.size() ? b.buffers[slot] : Binding{};
    if (kind == Bound::kUniform || binding < kDeviceBuffers) {
        if (b.threadgroupBasesUbo != 0 && slot == b.threadgroupBasesUbo - 1) {
            const uint32_t bytes = uint32_t(4 * b.threadgroupBases.size()), room = (bytes + 255) / 256 * 256;
            if (slabUsed_ + room > Device::kSlab) {
                slabs_.push_back(device_.newSlab());
                slabUsed_ = 0;
                if (slabs_.back().at == nullptr) {
                    slabs_.pop_back();
                    slabUsed_ = Device::kSlab;
                    return refuse(why, "no memory for the threadgroup's bases");
                }
            }
            if (bytes != 0) memcpy(slabs_.back().at + slabUsed_, b.threadgroupBases.data(), bytes);
            r.object = slabs_.back().memory, r.offset = slabUsed_, r.range = room;
            slabUsed_ += room;
            bounds_.push_back(r);
            return true;
        }
    }
    if (x.buffer != nullptr) {
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, std::string(nameOf(k)) + ": buffer " + n(slot) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        Place p;
        if (!placeOf(*x.buffer, x.offset, &p, why)) return false;
        const uint32_t align = std::max(device_.caps().uniformAlign, device_.caps().storageAlign);
        const uint64_t early = x.offset % align;
        r.object = p.memory, r.offset = x.offset - early, r.range = x.buffer->length() - r.offset;
        if (early != 0) pushes_[pushed_++] = uint32_t(early / 4);
        if (r.range == 0) r.object = 0;
    }
    bounds_.push_back(r);
    return true;
}

bool Recorder::bindTexture(const Kernel& k, const Bindings& b, uint32_t slot, uint32_t set, bool nulls, std::string* why) {
    const KernelTexture& t = k.textures[slot];
    const bool stored = t.kind == kTexImage;
    BoundRecord r{stored ? Bound::kImage : Bound::kTexture, uint16_t(set), uint16_t(slot + (stored ? kStorageImages : 0)), 0, 0, 0, 0};
    r.offset = t.dim | uint32_t(t.isArray) << 8 | uint32_t(t.element) << 16;
    const Texture* x = nullptr;
    if (!check::texture(k, slot, b, nulls, &x, why)) return false;
    const bool one = stored && t.levelOf != 0;
    if (x == nullptr || (one && (t.level == 0xff || t.level >= x->levels()))) {
        bounds_.push_back(r);
        return true;
    }
    const std::shared_ptr<Image> i = device_.image(*x, stored ? kUsedStorage : kUsedSampled, why);
    if (i == nullptr) return false;
    ViewRecord v{};
    v.type = typeOf(t);
    v.format = uint32_t(stored && device_.turned(x->format()) ? PixelFormat::kRGBA8Unorm : x->format());
    memcpy(v.swizzle, stored ? kPlain : x->swizzle(), 4);
    v.level = x->rootLevel() + (one ? t.level : 0);
    v.levels = stored ? 1 : x->levels();
    v.layer = x->rootSlice(), v.layers = x->slices();
    v.usage = stored ? kUsedStorage : kUsedSampled;
    r.object = device_.view(*i, v);
    touch(i, v.level, v.levels, v.layer, v.layers, uint8_t(Device::kWanted | (stored && t.write ? Device::kWritten : 0)));
    bounds_.push_back(r);
    return true;
}

const Shader* Recorder::stage(const Kernel& k, const Bindings& b, ShaderOptions* o, bool nulls, std::string* why) {
    const Caps& caps = device_.caps();
    o->has |= caps.shaders;
    const uint32_t align = std::max(caps.uniformAlign, caps.storageAlign);
    for (uint32_t i = 0; i < b.buffers.size() && i < 32; i++) {
        if (b.buffers[i].buffer == nullptr || b.buffers[i].offset % align == 0) continue;
        const bool bases = b.threadgroupBasesUbo != 0 && i == b.threadgroupBasesUbo - 1;
        if (i < k.numUbos && !bases) o->moved[0] |= 1u << i;
        if (i < k.numSsbos) o->moved[1] |= 1u << i;
    }
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if ((k.samplerMask >> i & 1) && i < b.samplers.size() && b.samplers[i] != nullptr && !b.samplers[i]->desc.normalizedCoordinates) o->texels |= 1u << i;
        const KernelTexture& t = k.textures[i];
        const uint32_t of = t.levelOf != 0 ? t.levelOf - 1u : i;
        if (t.kind == kTexImage && of < b.textures.size() && b.textures[of] != nullptr && device_.turned(b.textures[of]->format())) {
            o->textures[i].format = imageFormatOf(PixelFormat::kRGBA8Unorm) | kTurned;
            continue;
        }
        const uint32_t any = (t.read ? kNeedsAnyFormatRead : 0) | (t.write ? kNeedsAnyFormatWritten : 0);
        if (t.kind != kTexImage || (any & ~caps.has) == 0) continue;
        if (of < b.textures.size() && b.textures[of] != nullptr) o->textures[i].format = imageFormatOf(b.textures[of]->format());
    }
    const Shader* s = device_.shader(k, *o, why);
    if (s == nullptr) return nullptr;
    const uint32_t constants = s->uses.uniform | s->uses.constant;
    if ((o->moved[0] & ~constants) != 0 || (o->moved[1] & ~s->uses.device) != 0) {
        // (only what it reads: the words are counted by the buffers named here)
        o->moved[0] &= constants, o->moved[1] &= s->uses.device;
        if ((s = device_.shader(k, *o, why)) == nullptr) return nullptr;
    }
    if (uint32_t(__builtin_popcount(o->moved[0]) + __builtin_popcount(o->moved[1])) > kStagePushes) {
        refuse(why, std::string(nameOf(k)) + ": more than " + n(kStagePushes) + " buffers at offsets that are no multiples of " + n(align));
        return nullptr;
    }
    pushed_ = o->push;
    const ShaderUses& u = s->uses;
    for (uint32_t i = 0; i < 32; i++) {
        if ((u.uniform >> i & 1) && !bindBuffer(k, b, i, Bound::kUniform, o->set, i, why)) return nullptr;
        if ((u.constant >> i & 1) && !bindBuffer(k, b, i, Bound::kStorage, o->set, i, why)) return nullptr;
    }
    for (uint32_t i = 0; i < 32; i++) {
        if ((u.device >> i & 1) && !bindBuffer(k, b, i, Bound::kStorage, o->set, kDeviceBuffers + i, why)) return nullptr;
    }
    for (uint32_t i = 0; i < 32; i++) {
        if (((u.sampled | u.images) >> i & 1) && !bindTexture(k, b, i, o->set + 1, nulls, why)) return nullptr;
        if ((u.samplers >> i & 1) == 0) continue;
        SamplerDesc unbound;
        unbound.sAddress = unbound.tAddress = unbound.rAddress = 2;
        const uint32_t id = device_.sampler(i < b.samplers.size() && b.samplers[i] != nullptr ? b.samplers[i]->desc : unbound);
        bounds_.push_back(BoundRecord{Bound::kSampler, uint16_t(o->set + 1), uint16_t(kSamplers + i), id, 0, 0, 0});
    }
    return s;
}

// --- a draw ----------------------------------------------------------------------------------------------------------------------------------------

bool Recorder::draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsb, const Bindings& fsb, bool* opened, std::string* why) {
    *opened = false;
    const Stage &vs = program.vs, &fs = program.fs;
    if (vs.writesLayer || vs.writesViewport) return refuse(why, std::string(nameOf(vs.k)) + " picks a layer or a viewport: one of each is served");
    check::Window window;
    if (!check::draw(program, pass, d, vsb, &window, why)) return false;
    const uint32_t features = device_.caps().features;

    // --- the stages, for these attachments ---
    ShaderOptions fo = optionsOf(fs.k, kFragment), vo = optionsOf(vs.k, kVertex);
    fo.set = 2, fo.push = kStagePushes;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = render::attachmentOf(pass, i).texture;
        if (t == nullptr) continue;
        fo.colors |= uint32_t(t->info().element) << 2 * i;
        if (t->format() == PixelFormat::kA8Unorm) fo.alpha |= 1u << i;
    }
    fo.samples = program.samples;
    const VertexDescriptor& vd = program.vertexDescriptor;
    for (uint32_t i = 0; i < kMaxVertexAttributes; i++) {
        if (vd.attributes[i].format != VertexFormat::kInvalid) vo.attributes[i / 16] |= uint32_t(elementOf(vd.attributes[i].format)) << 2 * (i % 16);
    }
    if (d.primitive == Primitive::kPoint) vo.has |= kPoints;
    bounds_.clear();
    vertices_.clear();
    const Shader* pixel = nullptr;
    if (program.rasterizes) {
        if ((pixel = stage(fs.k, fsb, &fo, true, why)) == nullptr) return false;
        vo.flat = pixel->uses.flat;
    }
    const uint32_t words = pixel != nullptr && pushed_ > kStagePushes ? pushed_ : 0;
    const Shader* vertex = stage(vs.k, vsb, &vo, true, why);
    if (vertex == nullptr) return false;

    // --- the pipeline ---
    PipelineState s;
    s.vertex = vertex->id, s.fragment = pixel != nullptr ? pixel->id : 0;
    s.primitive = uint32_t(d.primitive);
    s.cull = d.cullMode, s.winding = d.winding;
    s.outlined = d.outlined, s.depthClamp = d.depthClamp;
    s.rasterizes = program.rasterizes;
    if (d.outlined && (features & kOutlines) == 0) return refuse(why, "triangles drawn as their outlines, which this GPU does not do");
    if (d.depthClamp && (features & kDepthClamp) == 0) return refuse(why, "depths clamped and not clipped, which this GPU does not do");
    if (pass.depth != nullptr) {
        s.depthCompare = d.depth.compare, s.depthWrite = d.depth.write;
        s.biased = d.bias.any();
        if (d.stencil.enabled) s.stencilTest = 1, s.front = stencilOf(d.stencil.front), s.back = stencilOf(d.stencil.back);
    }
    s.samples = program.samples;
    s.alphaToCoverage = program.alphaToCoverage && pixel != nullptr && (pixel->uses.colors & 1) && (fo.colors & 3) == 0;
    if (program.alphaToOne && (features & kAlphaToOne) == 0) return refuse(why, "alpha made one, which this GPU does not do");
    s.alphaToOne = program.alphaToOne;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (render::attachmentOf(pass, i).texture == nullptr) continue;
        s.blend[i] = blendOf(i == 0 ? program.blend : program.moreBlend[i - 1], pixel != nullptr && (pixel->uses.colors >> i & 1));
    }
    // (Metal has a vertex buffer at any of 31 numbers, Vulkan is sure of 16: they are counted anew)
    uint8_t slotOf[kMaxVertexBuffers];
    memset(slotOf, 0xff, sizeof slotOf);
    for (uint32_t a = 0; a < kMaxVertexAttributes; a++) {
        if ((vertex->uses.attributes >> a & 1) == 0) continue;
        const VertexAttribute& from = vd.attributes[a];
        if (from.format == VertexFormat::kInvalid || from.bufferIndex >= kMaxVertexBuffers || from.bufferIndex >= vsb.buffers.size() ||
            vsb.buffers[from.bufferIndex].buffer == nullptr) {
            return refuse(why, "[[attribute(" + n(a) + ")]] with nothing behind it");
        }
        uint8_t& slot = slotOf[from.bufferIndex];
        if (slot == 0xff) {
            slot = uint8_t(vertices_.size());
            const VertexLayout& l = vd.layouts[from.bufferIndex];
            const Binding& b = vsb.buffers[from.bufferIndex];
            VertexBufferRecord v{slot, 0, {}};
            if (!placeOf(*b.buffer, b.offset, &v.at, why)) return false;
            vertices_.push_back(v);
            const uint32_t rate = l.step == VertexStep::kPerInstance ? std::max(1u, l.stepRate) : 1;
            if (rate != 1 && (features & kInstanceRates) == 0) return refuse(why, "a vertex buffer stepped every " + n(rate) + " instances, which this GPU does not do");
            s.layouts[slot] = LayoutRecord{l.step == VertexStep::kConstant ? 0 : l.stride, uint32_t(l.step), rate};
        }
        s.attributes[a] = AttributeRecord{uint32_t(from.format), from.offset, slot};
    }

    // --- the pass, and the draw in it ---
    const uint32_t inputs = pixel != nullptr ? pixel->uses.inputs : 0;
    const bool joins = open_ && !clears(pass) && keyOf(pass) == key_ && (inputs & ~stream_.at<PassRecord>(passAt_)->inputs) == 0;
    if (!joins) {
        if (!begin(pass, inputs, why)) return false;
        *opened = true;
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (inputs >> i & 1) bounds_.push_back(BoundRecord{Bound::kInput, 3, uint16_t(kInputAttachments + i), targets_[i], 0, 0, 0});
    }
    DrawRecord r{};
    r.pipeline = device_.pipeline(s);
    r.bounds = uint32_t(bounds_.size()), r.vertexBuffers = uint32_t(vertices_.size());
    r.pushes = std::max(words, pushed_);
    r.indexed = d.indexBuffer == nullptr ? 0 : d.indexType == 0 ? 2 : 4;
    r.count = d.vertexCount, r.instances = d.instanceCount, r.first = d.indexBuffer == nullptr ? d.vertexStart : 0;
    r.baseVertex = d.baseVertex, r.baseInstance = d.baseInstance;
    if (d.indexBuffer != nullptr && !placeOf(*d.indexBuffer, d.indexOffset, &r.indices, why)) return false;
    r.indirect = d.indirect != nullptr;
    if (d.indirect != nullptr && !placeOf(*d.indirect, d.indirectOffset, &r.arguments, why)) return false;
    r.counting = d.visibilityMode, r.resets = d.visibilityReset;
    if (d.visibilityMode != 0 && !placeOf(*d.visibility, d.visibilityOffset, &r.counter, why)) return false;
    const Viewport& vp = d.viewport;
    const double view[6] = {vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar};
    for (uint32_t i = 0; i < 6; i++) r.viewport[i] = float(view[i]);
    const Scissor& drawn = window.drawn;
    // (a scissor beside the viewport: nothing, and not less than nothing)
    const bool some = int32_t(drawn.width) > 0 && int32_t(drawn.height) > 0;
    r.scissor = some ? Rect{drawn.x, drawn.y, drawn.width, drawn.height} : Rect{};
    memcpy(r.blendColor, d.blendColor, sizeof r.blendColor);
    if (s.biased) r.bias[0] = d.bias.constant, r.bias[1] = d.bias.slope, r.bias[2] = d.bias.clamp;
    r.frontReference = d.stencil.frontReference & 0xff, r.backReference = d.stencil.backReference & 0xff;
    const size_t boundBytes = bounds_.size() * sizeof(BoundRecord), vertexBytes = vertices_.size() * sizeof(VertexBufferRecord);
    auto* after = reinterpret_cast<uint8_t*>(stream_.addWith(Op::kDraw, r, boundBytes + vertexBytes + 4 * r.pushes) + 1);
    if (boundBytes != 0) memcpy(after, bounds_.data(), boundBytes);
    if (vertexBytes != 0) memcpy(after + boundBytes, vertices_.data(), vertexBytes);
    if (r.pushes != 0) memcpy(after + boundBytes + vertexBytes, pushes_, 4 * r.pushes);
    const uint32_t written = vertex->uses.written | vertex->uses.stored | (pixel != nullptr ? pixel->uses.written | pixel->uses.stored : 0);
    if (written != 0) stores_ = true;
    return true;
}

// --- a dispatch ---------------------------------------------------------------------------------------------------------------------------------------

bool Recorder::dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& b, std::string* why) {
    uint32_t shared = 0;
    if (!check::dispatch(k, args == nullptr ? groups : nullptr, local, b, &shared, why)) return false;
    const Caps& caps = device_.caps();
    for (uint32_t i = 0; i < 3; i++) {
        if (local[i] > caps.side[i]) return refuse(why, "a threadgroup of " + n(local[i]) + " along " + "xyz"[i] + ": this GPU has " + n(caps.side[i]) + " at most");
    }
    if (local[0] * local[1] * local[2] > caps.threads) return refuse(why, "a threadgroup of " + n(local[0] * local[1] * local[2]) + " threads: this GPU has " + n(caps.threads) + " at most");
    if (shared > caps.sharedBytes) return refuse(why, n(shared) + " bytes of threadgroup memory: this GPU has " + n(caps.sharedBytes) + " at most");
    endPass();
    ShaderOptions o = optionsOf(k, kKernel);
    o.sharedBytes = shared;
    bounds_.clear();
    const Shader* s = stage(k, b, &o, false, why);
    if (s == nullptr) return false;
    DispatchRecord r{};
    r.pipeline = device_.kernel(s->id, local);
    r.bounds = uint32_t(bounds_.size()), r.pushes = pushed_;
    r.indirect = args != nullptr;
    if (args != nullptr && !placeOf(*args, argsOffset, &r.arguments, why)) return false;
    for (uint32_t i = 0; i < 3 && args == nullptr; i++) r.groups[i] = groups[i];
    const size_t boundBytes = bounds_.size() * sizeof(BoundRecord);
    auto* after = reinterpret_cast<uint8_t*>(stream_.addWith(Op::kDispatch, r, boundBytes + 4 * r.pushes) + 1);
    if (boundBytes != 0) memcpy(after, bounds_.data(), boundBytes);
    if (r.pushes != 0) memcpy(after + boundBytes, pushes_, 4 * r.pushes);
    if (s->uses.written != 0) serial_++;
    showRows();
    return true;
}

// --- copies ----------------------------------------------------------------------------------------------------------------------------------------------

bool Recorder::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear, uint32_t rotation,
                    std::string* why) {
    if (!check::blit(src, srcLevel, s, dst, dstLevel, d, linear, rotation, why)) return false;
    if (src.samples() != 1 && src.info().depth) return refuse(why, "a resolve of depths, which Vulkan 1.1 has not");
    endPass();
    const std::shared_ptr<Image> from = device_.image(src, 0, why), to = from != nullptr ? device_.image(dst, 0, why) : nullptr;
    if (to == nullptr) return false;
    const TextureLevel L = dst.level(dstLevel);
    const bool all = d.x == 0 && d.y == 0 && d.w == L.width && d.h == L.height;
    BlitRecord r{};
    r.from = from->id(), r.to = to->id();
    r.fromLevel = src.rootLevel() + srcLevel, r.toLevel = dst.rootLevel() + dstLevel;
    const uint32_t fromSlice = src.rootSlice() + s.slice, toSlice = dst.rootSlice() + d.slice;
    (from->is3d() ? r.fromZ : r.fromLayer) = fromSlice;
    (to->is3d() ? r.toZ : r.toLayer) = toSlice;
    r.source = Rect{s.x, s.y, s.w, s.h}, r.target = Rect{d.x, d.y, d.w, d.h};
    r.linear = linear, r.turn = rotation;
    touch(from, r.fromLevel, 1, fromSlice, 1, Device::kWanted);
    touch(to, r.toLevel, 1, toSlice, 1, uint8_t((all ? Device::kReplaced : Device::kWanted) | Device::kWritten));
    stream_.add(Op::kBlit, r);
    showRows();
    return true;
}

bool Recorder::copyRows(const render::RowsCopy& c, const Texture& t, bool intoTexture, std::vector<render::Rows>, std::string* why) {
    RowsRecord r{};
    if (!placeOf(*c.buffer, c.offset, &r.memory, why)) return false;
    endPass();
    const std::shared_ptr<Image> i = device_.image(t, 0, why);
    if (i == nullptr) return false;
    const TextureLevel L = t.level(c.level);
    const bool all = intoTexture && c.at.x == 0 && c.at.y == 0 && c.at.w == L.width && c.at.h == L.height;
    r.image = i->id(), r.level = t.rootLevel() + c.level, r.layers = r.depth = 1;
    r.rowBytes = c.bytesPerRow, r.at = Rect{c.at.x, c.at.y, c.at.w, c.at.h};
    const uint32_t slice = t.rootSlice() + c.at.slice;
    touch(i, r.level, 1, slice, c.depth, uint8_t((all ? Device::kReplaced : Device::kWanted) | (intoTexture ? Device::kWritten : 0)));
    for (uint32_t z = 0; z < c.depth; z++) {
        RowsRecord one = r;
        (i->is3d() ? one.z : one.layer) = slice + z;
        one.memory.offset += z * c.bytesPerImage;
        stream_.add(intoTexture ? Op::kUpload : Op::kDownload, one);
    }
    if (!intoTexture) serial_++;
    showRows();
    return true;
}

void Recorder::copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) {
    endPass();
    CopyRecord r{};
    r.bytes = length;
    std::string why;
    if (!placeOf(from, fromOffset, &r.from, &why) || !placeOf(to, toOffset, &r.to, &why)) {
        failure_ = "a copy: " + why;
        return;
    }
    if (length != 0) stream_.add(Op::kCopy, r);
    serial_++;
}
void Recorder::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    endPass();
    FillRecord r{};
    r.bytes = length, r.value = value;
    std::string why;
    if (!placeOf(b, offset, &r.at, &why)) {
        failure_ = "a fill: " + why;
        return;
    }
    if (length != 0) stream_.add(Op::kFill, r);
    serial_++;
}

// --- the whole ----------------------------------------------------------------------------------------------------------------------------------------------

void Recorder::append(engine::Recorder& from) {
    Recorder& other = static_cast<Recorder&>(from);
    endPass();
    other.endPass();
    for (Device::Touched& t : other.touched_) {
        Device::Touched& mine = touched(t.image);
        const Image& i = *t.image;
        for (uint32_t part = 0; part < t.parts.size(); part++) {
            const uint8_t theirs = t.parts[part];
            uint8_t& known = mine.parts[part];
            if (theirs == 0) continue;
            if (i.overBuffer() && (theirs & Device::kWanted) && (serial_ != 0 || known != 0)) {
                const uint32_t level = part / i.slices();
                i.copy(&stream_, Op::kUpload, level, part % i.slices(), i.whole(level));
                known |= Device::kReplaced | Device::kTouched;
            }
            known = known == 0 ? theirs : uint8_t(known | (theirs & Device::kWritten));
        }
    }
    stream_.append(other.stream_);
    serial_ += other.serial_;
    slabs_.insert(slabs_.begin(), other.slabs_.begin(), other.slabs_.end());   // (this one's last is still being filled)
    if (slabs_.size() == other.slabs_.size()) slabUsed_ = Device::kSlab;
    other.slabs_.clear();
    other.slabUsed_ = Device::kSlab;
    other.stream_.clear();
    other.touched_.clear();
    other.touchedAt_.clear();
    other.hasPass_ = false;
    other.serial_ = 0;
    hasPass_ = false;
    if (failure_.empty()) failure_ = other.failure_;
}

void Recorder::run() {
    endPass();
    std::string why;
    if (!device_.play(touched_, stream_, &why) && failure_.empty()) failure_ = why.empty() ? "the driver did not do it" : why;
    stream_.clear();
    touched_.clear();
    touchedAt_.clear();
    hasPass_ = false;
    device_.giveBack(slabs_);
    slabUsed_ = Device::kSlab;
}

}  // namespace arcturus::engine::vulkan

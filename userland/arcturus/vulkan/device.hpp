// The engine's device over a Vulkan driver, wherever the driver is (stream.hpp: Link): memory both share, and what Metal's
// textures, samplers, functions and pipelines have become on its side.
//
// SPDX-License-Identifier: MIT
//
// A texture is two things here. The engine's own rows, which the processor reads and writes as for any other device, and an
// image of the driver's, in whatever order the GPU likes best. Either may be the newer: Image keeps which, for every slice of
// every level, and what is copied across is only what somebody is about to read.
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/job_transport.hpp"
#include "core/recorder.hpp"
#include "core/texture.hpp"
#include "vulkan/shader.hpp"
#include "vulkan/stream.hpp"

namespace arcturus::engine::vulkan {

// the device over LINK; nullptr when there is no link
std::unique_ptr<Transport> openDevice(std::unique_ptr<Link> link);

class Device;

class Image {
public:
    Image(Device& device, const Texture& root, uint32_t id, uint32_t usage);
    ~Image();

    uint32_t id() const { return id_; }
    uint32_t levels() const { return uint32_t(levels_.size()); }
    uint32_t slices() const { return slices_; }
    uint32_t part(uint32_t level, uint32_t slice) const { return level * slices_ + slice; }
    TextureLevel level(uint32_t l) const { return levels_[l]; }
    bool is3d() const { return record_.type == uint32_t(TextureType::k3D); }
    // its rows are also an IOSurface's, or a buffer's: read and written where the engine does not see it
    bool shared() const { return surface_ || overBuffer_; }
    bool overBuffer() const { return overBuffer_; }
    // a rectangle of a slice of a level, between the image and the rows (PLANE 1: the stencil's)
    void copy(Stream* s, Op op, uint32_t level, uint32_t slice, const Rect& r) const;
    // Rows whoever has the driver cannot reach (an IOSurface's, with the driver in another process) have a copy in memory he
    // can: a slice of a level brought into it before he reads there, or out of it after he wrote
    bool apart() const { return apart_ != nullptr; }
    void bring(uint32_t level, uint32_t slice, bool in) const;
    Rect whole(uint32_t level) const { return Rect{0, 0, levels_[level].width, levels_[level].height}; }

private:
    friend class Device;
    struct Part {
        bool imageNewer = false;     // (where RECTS do not say otherwise)
        std::vector<Rect> rects;     // where the rows are the newer
    };
    struct Seen {
        ViewRecord view;
        uint32_t id;
    };
    Device& device_;
    std::shared_ptr<Buffer> buffer_;
    ImageRecord record_{};
    uint32_t id_, slices_;
    std::vector<TextureLevel> levels_;
    Place rows_;
    uint8_t *theirs_ = nullptr, *apart_ = nullptr;   // the rows as this process has them, and the copy
    uint64_t sliceBytes_, stencilAt_ = 0, stencilPitch_ = 0;
    bool stencil_ = false, surface_, overBuffer_;
    std::vector<Part> parts_;
    std::vector<Seen> views_;
};

struct Shader {
    uint32_t id;
    ShaderUses uses;
};

class Device final : public JobTransport {
public:
    explicit Device(std::unique_ptr<Link> link);
    ~Device() override;

    std::shared_ptr<engine::Recorder> newRecorder() override;
    void textureRead(const Texture& root, uint32_t level, uint32_t slice, uint32_t slices) override;
    void textureWritten(const Texture& root, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t slice, uint32_t slices) override;

    const char* driverName() const override { return link_->device(); }
    uint32_t lanes() const override { return caps().lanes; }
    uint32_t threads() const override { return caps().threads; }
    // whether a shader writes this format as another
    bool turned(PixelFormat f) const { return f == PixelFormat::kBGRA8Unorm && (caps().features & kStoresBgra) == 0; }
    const Caps& caps() const { return link_->caps(); }

    // the image of T's root, of use for USAGE (ImageUsage) from here on; nullptr with *WHY
    std::shared_ptr<Image> image(const Texture& t, uint32_t usage, std::string* why);
    // the same view of it is the same number (V's own ID and IMAGE are filled in here)
    uint32_t view(Image& i, ViewRecord v);
    uint32_t sampler(const SamplerDesc& d);
    const Shader* shader(const Kernel& k, const ShaderOptions& o, std::string* why);
    uint32_t pipeline(const PipelineState& s);
    uint32_t kernel(uint32_t shader, const uint32_t local[3]);
    // where memory of this device's own begins is; false for memory that is not (an IOSurface's)
    bool place(const Buffer& b, uint64_t offset, Place* p);

    // memory for what a command buffer brings along, SLAB bytes at a time
    struct Slab {
        uint8_t* at = nullptr;
        uint32_t memory = 0;
    };
    static constexpr uint32_t kSlab = 65536;
    Slab newSlab();
    void giveBack(std::vector<Slab>& slabs);

    // What a command buffer does to an image: PARTS by part(), each a set of these. First come the copies in of what it
    // reads and the rows have newer (OPENING), last the copies out of what others look for in the rows (CLOSING).
    enum Touch : uint8_t { kWanted = 1, kReplaced = 2, kWritten = 4, kTouched = 8 };   // REPLACED: all of it, unread
    struct Touched {
        std::shared_ptr<Image> image;
        std::vector<uint8_t> parts;
        uint32_t serial = 0;   // (Recorder: the rows as they were when they were last copied in)
    };
    bool play(const std::vector<Touched>& touched, const Stream& work, std::string* why);

protected:
    void* allocate(uint64_t bytes) override;
    void release(void* at, uint64_t bytes) override;
    bool surfacesDrawing(const std::vector<uint32_t>& surfaces, uint32_t number) override { return link_->drawing(surfaces, number); }
    void surfacesDrawn(uint32_t number) override { link_->drawn(number); }

private:
    friend class Image;
    void letGo(uint32_t image);
    bool playNow(std::vector<const Stream*> streams, std::string* why);

    struct Program {
        std::vector<uint32_t> words;
        ShaderOptions options;
        Shader shader;
        std::string refused;
    };
    struct SamplerKey {
        SamplerDesc desc;
        uint32_t id;
    };
    std::unique_ptr<Link> link_;
    std::mutex playing_;   // held around taking THINGS_ and playing them, before LOCK_
    std::mutex lock_;      // what follows, and every Image's parts and views
    Stream things_;
    uint32_t next_ = 1;
    std::unordered_map<const void*, uint32_t> memory_;
    std::unordered_multimap<uint64_t, std::unique_ptr<Program>> programs_;
    std::unordered_multimap<uint64_t, std::pair<PipelineState, uint32_t>> pipelines_;
    std::vector<KernelRecord> kernels_;
    std::vector<SamplerKey> samplers_;
    std::vector<Slab> spare_;
};

}  // namespace arcturus::engine::vulkan

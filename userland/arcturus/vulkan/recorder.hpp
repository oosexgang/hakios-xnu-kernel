// A command buffer's work as the stream a Vulkan driver is given (stream.hpp).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/recorder.hpp"
#include "vulkan/device.hpp"

namespace arcturus::engine::vulkan {

class Recorder final : public engine::Recorder {
public:
    explicit Recorder(Device& device) : device_(device) {}
    ~Recorder() override { device_.giveBack(slabs_); }

    bool draw(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vs, const Bindings& fs, bool* opened, std::string* why) override;
    bool clear(const RenderPass& pass, std::string* why) override;
    bool dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& bindings,
                  std::string* why) override;
    bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear, uint32_t rotation,
              std::string* why) override;
    void copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) override;
    bool copyRows(const render::RowsCopy& c, const Texture& t, bool intoTexture, std::vector<render::Rows> rows, std::string* why) override;
    void fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) override;
    void barrier() override;
    void append(engine::Recorder& other) override;
    void run() override;
    std::string failure() const override { return failure_; }

private:
    // the attachments of a pass: the same ones, the same pass
    struct PassKey {
        uint64_t texture[2 * kMaxColorOutputs + 2] = {};
        uint32_t level[2 * kMaxColorOutputs + 2] = {}, slice[2 * kMaxColorOutputs + 2] = {};
        uint32_t width = 0, height = 0;
        bool operator==(const PassKey& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    static PassKey keyOf(const RenderPass& pass);
    static bool clears(const RenderPass& pass);
    bool begin(const RenderPass& pass, uint32_t inputs, std::string* why);
    void endPass();

    // K's shader for what is bound, and all of that into BOUNDS_ and PUSHES_ (from word O->push on)
    const Shader* stage(const Kernel& k, const Bindings& b, ShaderOptions* o, bool nulls, std::string* why);
    bool bindBuffer(const Kernel& k, const Bindings& b, uint32_t slot, Bound kind, uint32_t set, uint32_t binding, std::string* why);
    bool bindTexture(const Kernel& k, const Bindings& b, uint32_t slot, uint32_t set, bool nulls, std::string* why);

    bool placeOf(const Buffer& b, uint64_t offset, Place* p, std::string* why);
    // PARTS of an image used, before the pass it is used in begins
    void touch(const std::shared_ptr<Image>& i, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices, uint8_t how);
    Device::Touched& touched(const std::shared_ptr<Image>& i);
    // the rows of what was written and is a buffer's too, for whoever reads that
    void showRows();

    Device& device_;
    Stream stream_;
    std::vector<Device::Touched> touched_;
    std::unordered_map<const Image*, size_t> touchedAt_;
    std::vector<std::pair<std::shared_ptr<Image>, uint32_t>> unshown_;   // (image, part)
    uint32_t serial_ = 0;       // how many times buffers were written

    bool open_ = false, stores_ = false, hasPass_ = false;
    size_t passAt_ = 0;         // the last pass's record, open or not, when HAS_PASS_
    PassKey key_;
    uint32_t targets_[kMaxColorOutputs] = {};   // the views drawn into

    std::vector<BoundRecord> bounds_;
    std::vector<VertexBufferRecord> vertices_;
    uint32_t pushes_[32] = {}, pushed_ = 0;

    std::vector<Device::Slab> slabs_;
    uint32_t slabUsed_ = Device::kSlab;
    std::string failure_;
};

}  // namespace arcturus::engine::vulkan

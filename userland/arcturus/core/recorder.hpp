// What a command buffer records into where the device takes work as jobs, not as packets (Transport::takesJobs).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/compute.hpp"
#include "core/render.hpp"

namespace arcturus::engine {

class Recorder {
public:
    virtual ~Recorder() = default;

    // Each false with *WHY when the work is not one the device serves; nothing is recorded then.
    // OPENED: the draw began a pass of its own
    virtual bool draw(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vs, const Bindings& fs, bool* opened, std::string* why) = 0;
    virtual bool clear(const RenderPass& pass, std::string* why) = 0;
    // GROUPS, or (ARGS set) the three counts at ARGS_OFFSET when it runs
    virtual bool dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& bindings,
                          std::string* why) = 0;
    virtual bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                      uint32_t rotation, std::string* why) = 0;
    virtual void copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) = 0;
    // between C's buffer and T, which is C's texture; ROWS are the same copies by their GPU addresses
    virtual bool copyRows(const render::RowsCopy& c, const Texture& t, bool intoTexture, std::vector<render::Rows> rows, std::string* why) = 0;
    virtual void fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) = 0;
    // what the draws of the open pass stored is there for those after
    virtual void barrier() = 0;
    // OTHER's work after this one's. The two are of one device, and so of one class
    virtual void append(Recorder& other) = 0;
    // all of it, on the device's own thread
    virtual void run() = 0;
    // why it did not all come to be, once it has run; nothing where it did
    virtual std::string failure() const { return {}; }
};

}  // namespace arcturus::engine

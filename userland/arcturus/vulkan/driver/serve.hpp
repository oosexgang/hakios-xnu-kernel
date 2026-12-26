// The process that has the Vulkan driver, and those that ask it to draw (wire.hpp): one region of memory, and for each of
// them a device of its own.
//
// SPDX-License-Identifier: MIT
//
// Nobody who asks is trusted. A process names memory by a number only its own device knows, a stream is copied before it is
// read, and what the region gives out holds zeros, whoever had it before.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "vulkan/driver/driver.hpp"
#include "vulkan/wire.hpp"

namespace arcturus::engine::vulkan {

class Region {
public:
    explicit Region(const Given& is) : is_(is) { free_[0] = is.bytes; }
    const Given& is() const { return is_; }
    // BYTES of it (whole kPages), filled with zeros, and where they start; false: there is no such room
    bool take(uint64_t bytes, uint64_t* at);
    void give(uint64_t at, uint64_t bytes);
    uint64_t left();

    static constexpr uint64_t kPage = 65536;

private:
    const Given is_;
    std::mutex lock_;
    std::map<uint64_t, uint64_t> free_;   // by place: how much
};

// One process that asks. What is asked comes in one call at a time
class Served {
public:
    // Who can put a part of the region into the process, and take it out again
    struct Mapper {
        virtual ~Mapper() = default;
        virtual bool map(uint64_t at, uint64_t bytes, uint64_t* address) = 0;
        // false: the process may still reach it
        virtual bool unmap(uint64_t at, uint64_t bytes, uint64_t address) = 0;
    };
    // GET as openDriver() has it
    Served(void* get, Region& region) : get_(get), region_(region) {}
    ~Served();
    Served(const Served&) = delete;
    Served& operator=(const Served&) = delete;

    // IN and DATA as they came. False: refused, with *WHY for a log. ANSWER is a kWireAnswer
    bool answer(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, Mapper& mapper, uint64_t out[2], std::string* answer, std::string* why);
    const char* device() const { return driver_ != nullptr ? driver_->device() : "none"; }
    uint64_t held() const { return held_; }

private:
    struct Piece {
        uint64_t at, bytes, address;
    };
    bool play(const void* words, uint64_t count, uint64_t out[2], std::string* answer);

    void* get_;
    Region& region_;
    std::unique_ptr<Driver> driver_;
    std::map<uint32_t, Piece> pieces_;
    uint64_t held_ = 0;
    Stream stream_;
};

// Whether the GPU and the processor see each other's writes in the region, tried on the GPU itself; false with *WHY
bool regionWorks(void* get, const Given& region, std::string* device, std::string* why);

}  // namespace arcturus::engine::vulkan

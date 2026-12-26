// The far side of the wire to a Vulkan driver, for tests: what gsi/gpud is on a phone.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "vulkan/driver/serve.hpp"

namespace arcturus::engine::vulkan::test {

struct Far final : Served::Mapper {
    // a region of BYTES, as an AHardwareBuffer or as an address
    Far(uint64_t bytes, bool hardware);
    ~Far() override;
    bool map(uint64_t at, uint64_t bytes, uint64_t* address) override;
    bool unmap(uint64_t at, uint64_t bytes, uint64_t address) override;
    bool ask(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered);

    Compiled compiled;
    Given given;
    std::unique_ptr<Region> region;
    std::unique_ptr<Served> served;
    int mapped = 0;
    std::string last;   // why the last call that was refused was

private:
    std::mutex lock_;
    void* base_;
    uint64_t all_;
};

}  // namespace arcturus::engine::vulkan::test

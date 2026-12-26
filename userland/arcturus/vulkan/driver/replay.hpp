// Work written down on one machine and done again on another, to be compared: what a phone's Vulkan driver makes of the
// scenes the engine is tested with (tests/metal/compare.mm, whose pictures a Mac's own GPU has confirmed).
//
// SPDX-License-Identifier: MIT
//
// A file is kTryMagic and then Items, each with its bytes after it, on a multiple of 8. Memory in it has the numbers it had
// when it was written down. Only what changed is there: before a stream what the processor wrote, after it what the GPU did.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "vulkan/driver/serve.hpp"
#include "vulkan/stream.hpp"

namespace arcturus::engine::vulkan {

constexpr uint64_t kTryMagic = 0x3159525456524155ull;   // "UARVTRY1"
struct Item {
    enum What : uint32_t { kScene = 1, kAllocate, kRelease, kWrite, kPlay, kExpect, kLanes };
    uint32_t what, memory;    // (kLanes: what is expected of this scene holds for SIMD-groups of MEMORY lanes)
    uint64_t offset, bytes;   // (of an allocation there are no bytes after it, only its size)
};

struct Verdict {
    std::string scene, refused;            // why the driver did not do all of it
    uint32_t lanes = 0;                    // not 0: it cannot be compared, for it was drawn with SIMD-groups of so many
    uint64_t words = 0, near = 0, far = 0; // of 4 bytes that the GPU wrote: all, a rounding away, and wrong
    std::string first;                     // the first of the wrong ones
};
// The file on LINK, SAID told of each scene; false with *WHY where the file is not one
bool replay(const std::vector<uint8_t>& file, Link& link, const std::function<void(const Verdict&)>& said, std::string* why);

// a device to do that on, with its memory in REGION; GET as openDriver() has it
std::unique_ptr<Link> openOverRegion(void* get, Region& region, std::string* why);

}  // namespace arcturus::engine::vulkan

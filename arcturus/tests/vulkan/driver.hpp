// A Vulkan driver for tests: it holds every call it is given to the specification, and does the work on the processor.
//
// SPDX-License-Identifier: MIT
//
// What is under test is the whole road from Metal to Vulkan (vulkan/): the recorder, the stream, the driver's side of it and
// the shaders. The device here does what the engine's own executor for the processor does, which is held to a real GPU
// (tests/metal/compare.mm), so a picture that comes out wrong here was asked for wrongly. And it looks for what no picture shows:
// work not made to wait for what it reads, an image in another layout than was said, contents nobody promised to keep (they are
// spoiled at once), things used after they were destroyed or never destroyed at all.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/gpu.hpp"

namespace arcturus::engine::vulkan::test {
// the engine's own device for jobs, over this driver; nullptr with *WHY
std::unique_ptr<Transport> openDevice(std::string* why);
// whether ARCTURUS_ENGINE_THROUGH_VULKAN=1 asks for it in place of the processor
bool asked();
// its vkGetInstanceProcAddr, for openDriver
void* driver();
// how many times it was given what Vulkan does not allow (each is printed); 0 again when RESET
unsigned complaints(bool reset = false);
// a device that is less than this one, from the next one opened on
struct Device {
    uint32_t uniformAlign = 64, storageAlign = 16;
    bool anyFormat = true;          // storage images need not name their format
    bool demote = true;             // VK_EXT_shader_demote_to_helper_invocation
    bool subgroups = true;          // SIMD-groups of 32 may be asked for
    bool strange = false;           // what Vulkan has and this driver has not is passed over, and is no complaint
};
void setDevice(const Device& d);
}  // namespace arcturus::engine::vulkan::test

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
// ...and with the driver on the far side of a wire (vulkan/wire.hpp), as it is on a phone; both ends are here
std::unique_ptr<Transport> openFar(std::string* why);
// whether ARCTURUS_ENGINE_THROUGH_VULKAN asks for it in place of the processor: 1, or 2 for openFar()
bool asked();
// its vkGetInstanceProcAddr, for openDriver
void* driver();
// how many pipelines were compiled since the last call: not found in the cache that came with them
unsigned compiledAnew();
// what a driver that was given up on left behind is forgotten: the next one may open
void forget();
// an AHardwareBuffer is an address here, and all of them this long
void setHardwareBytes(uint64_t bytes);
// how many times it was given what Vulkan does not allow (each is printed); 0 again when RESET
unsigned complaints(bool reset = false);
// a device that is less than this one, from the next one opened on
struct Device {
    uint32_t uniformAlign = 64, storageAlign = 16;
    bool anyFormat = true;          // storage images need not name their format
    bool demote = true;             // VK_EXT_shader_demote_to_helper_invocation
    bool subgroups = true;          // SIMD-groups of 32 may be asked for
    bool storesBgra = true;         // a BGRA8 image may be a storage image
    bool extras = true;             // stencils written by a shader, layers chosen by a vertex
    bool stale = false;             // the GPU sees memory it was given as it was when it was given
    bool hangs = false;             // the GPU never says it is done
    bool strange = false;           // what Vulkan has and this driver has not is passed over, and is no complaint
    uint32_t lanes = 128;           // of a SIMD-group where nothing else is asked for
    uint32_t operations = 0xff;     // what one can do, VkSubgroupFeatureFlags
};
void setDevice(const Device& d);
// ARCTURUS_ENGINE_CAPTURE=FILE: what openDevice()'s device is given to do is written there (vulkan/driver/replay.hpp), for a
// GPU that has little more than any phone's; what comes next is of the scene of this name
void scene(const char* name);
std::unique_ptr<Transport> openCapture(const char* file, std::string* why);
}  // namespace arcturus::engine::vulkan::test

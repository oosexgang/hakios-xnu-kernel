// The engine and a Vulkan driver in two processes: what is asked of the one that has the driver, and what carries it there.
//
// SPDX-License-Identifier: MIT
//
// On a phone the driver is Android's, and only a process of Android's can load it: gsi/gpud. The memory both sides see is a
// part of one region that process made (driver/serve.hpp), mapped into the asker's; a stream is short enough to go with the
// call, or is left in that memory. remote.cpp asks, driver/serve.cpp answers, iokit_wire.cpp is the way there from Darwin.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vulkan/stream.hpp"

namespace arcturus::engine::vulkan {

constexpr uint32_t kWireVersion = 2;
// The type of the kernel's client the calls go through (gsi/kernel/gsi_gpu.h: GSI_GPU_VULKAN_CLIENT), 'ARVK'
constexpr uint32_t kWireClient = 0x4152564bu;
constexpr size_t kWireMost = 60 * 1024;   // bytes that go with a call; the kernel carries 64 KB

enum class Ask : uint32_t {
    kOpen = 1,       // kWireVersion; Hello comes back
    kAllocate = 2,   // bytes; its number and where it is in this process come back
    kRelease = 3,    // its number
    kPlay = 4,       // a stream goes along; 1 comes back, or 0 and why not
    kPlayThere = 5,  // the memory's number, where in it, and how many words
};
struct Hello {
    Caps caps;
    char device[64];
};

// One process's way to the other. Calls come from several threads
class Wire {
public:
    virtual ~Wire() = default;
    // Link's drawing() and drawn(), which whoever carries the calls does himself: the driver knows of no surface
    virtual bool drawing(const std::vector<uint32_t>& surfaces, uint32_t number) { return (void)surfaces, (void)number, false; }
    virtual void drawn(uint32_t number) { (void)number; }
    // WHAT with IN's numbers and BYTES of DATA; up to two numbers into OUT and *ANSWERED bytes at most into ANSWER, and how
    // many those are. False: it did not get there, or was refused
    virtual bool ask(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered) = 0;
};

// the driver at the other end of WIRE; nullptr with *WHY
std::unique_ptr<Link> openRemote(std::unique_ptr<Wire> wire, std::string* why);
// the way to gsi/gpud through the kernel; nullptr with *WHY where there is none (and in every build but iOS's)
std::unique_ptr<Wire> openWire(std::string* why);

}  // namespace arcturus::engine::vulkan

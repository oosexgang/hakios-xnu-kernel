// SPDX-License-Identifier: MIT
//
// The way from a process of Darwin's to the phone's Vulkan driver: a client of the accelerator, whose calls the kernel takes
// to darwin-gpud as they are (gsi/iokit/GsiGpu.cpp).
#include "vulkan/wire.hpp"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && (TARGET_OS_IPHONE || defined(ARCTURUS_ENGINE_IOKIT))
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

namespace arcturus::engine::vulkan {

namespace {
class KernelWire final : public Wire {
public:
    explicit KernelWire(io_connect_t c) : c_(c) {}
    ~KernelWire() override { IOServiceClose(c_); }
    bool ask(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered) override {
        uint32_t numbers = 2;
        return IOConnectCallMethod(c_, uint32_t(what), in, count, data, bytes, out, &numbers, answer, answered) == KERN_SUCCESS;
    }

    // the kernel's display and its locks of a surface wait for what is named so (gsi/iokit/GsiGpu.cpp): a queue, a number
    // in it, how many, and for each of them a word that is not read here and its ID
    bool drawing(const std::vector<uint32_t>& surfaces, uint32_t number) override {
        constexpr size_t kMost = 64;
        const size_t count = surfaces.size() < kMost ? surfaces.size() : kMost;
        uint64_t words[3 + 2 * kMost] = {0, number, count};
        for (size_t i = 0; i < count; i++) words[3 + 2 * i + 1] = surfaces[i];
        return IOConnectCallStructMethod(c_, kNameWrites, words, (3 + 2 * count) * sizeof words[0], nullptr, nullptr) == KERN_SUCCESS;
    }
    void drawn(uint32_t number) override {
        const uint64_t in[2] = {0, number};
        IOConnectCallScalarMethod(c_, kWritesDone, in, 2, nullptr, nullptr);
    }

private:
    static constexpr uint32_t kNameWrites = 0x10c, kWritesDone = 9;
    io_connect_t c_;
};
}  // namespace

std::unique_ptr<Wire> openWire(std::string* why) {
    const io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
    io_connect_t c = 0;
    const kern_return_t r = s != 0 ? IOServiceOpen(s, mach_task_self(), kWireClient, &c) : KERN_FAILURE;
    if (s != 0) IOObjectRelease(s);
    if (r != KERN_SUCCESS) return *why = "the phone's Vulkan driver is not offered here", nullptr;
    return std::make_unique<KernelWire>(c);
}

}  // namespace arcturus::engine::vulkan
#else
namespace arcturus::engine::vulkan {
std::unique_ptr<Wire> openWire(std::string* why) { return *why = "the phone's Vulkan driver is another process's on a phone alone", nullptr; }
}  // namespace arcturus::engine::vulkan
#endif

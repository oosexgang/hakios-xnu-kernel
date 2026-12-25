// The driver on the far side of a wire (vulkan/wire.hpp): the two ends of gsi/gpud's road in one process, with a region of
// memory between them as there.
//
// SPDX-License-Identifier: MIT
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include "tests/vulkan/far.hpp"

#include <sys/mman.h>

#include <cstdio>

#include "tests/vulkan/driver.hpp"
#include "vulkan/device.hpp"

namespace arcturus::engine::vulkan::test {

Far::Far(uint64_t bytes, bool hardware) {
    // (whole 64 KB, which mmap does not promise)
    all_ = bytes + Region::kPage;
    base_ = mmap(nullptr, size_t(all_), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    auto* at = reinterpret_cast<uint8_t*>((uintptr_t(base_) + Region::kPage - 1) / Region::kPage * Region::kPage);
    given = Given{at, bytes, hardware ? at : nullptr, &compiled};
    setHardwareBytes(bytes);
    region = std::make_unique<Region>(given);
    served = std::make_unique<Served>(driver(), *region);
}
Far::~Far() {
    served = nullptr;
    munmap(base_, size_t(all_));
}
bool Far::map(uint64_t at, uint64_t, uint64_t* address) { return *address = uint64_t(uintptr_t(given.at + at)), mapped++, true; }
bool Far::unmap(uint64_t, uint64_t, uint64_t) { return mapped--, true; }

bool Far::ask(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered) {
    // (as a channel has it: one call at a time, and copies on both ends)
    std::lock_guard<std::mutex> g(lock_);
    std::vector<uint64_t> sent((bytes + 7) / 8);
    if (bytes != 0) memcpy(sent.data(), data, bytes);
    std::string said, why;
    if (!served->answer(what, in, count, sent.data(), bytes, *this, out, &said, &why)) {
        last = why;
        return false;
    }
    *answered = std::min(*answered, said.size());
    if (*answered != 0) memcpy(answer, said.data(), *answered);
    return true;
}

namespace {
// (the wire is the engine's to end; the far side outlives it)
class Over final : public Wire {
public:
    explicit Over(std::unique_ptr<Far> to) : to_(std::move(to)) {}
    bool ask(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered) override {
        const bool ok = to_->ask(what, in, count, data, bytes, out, answer, answered);
        if (!ok) std::fprintf(stderr, "far: %s\n", to_->last.c_str());
        return ok;
    }

private:
    std::unique_ptr<Far> to_;
};
}  // namespace

std::unique_ptr<Transport> openFar(std::string* why) {
    auto link = openRemote(std::make_unique<Over>(std::make_unique<Far>(1ull << 30, true)), why);
    return link != nullptr ? vulkan::openDevice(std::move(link)) : nullptr;
}

}  // namespace arcturus::engine::vulkan::test
#endif

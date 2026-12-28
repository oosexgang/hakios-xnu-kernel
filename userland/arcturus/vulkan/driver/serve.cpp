// SPDX-License-Identifier: MIT
#include "vulkan/driver/serve.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace arcturus::engine::vulkan {

namespace {
uint64_t whole(uint64_t bytes) { return (bytes + Region::kPage - 1) / Region::kPage * Region::kPage; }
/* Where the two sizes keep: a surface's texture and its rows are 6 to 12 MB, the command slabs 256 KB
   and less. Cutting each from its own end of the region keeps the churn of the small pieces from
   leaving room enough in all and none in one piece (seen on an Adreno 830: "no room for 5983744
   bytes, 44564480 are left"). */
constexpr uint64_t kLargePiece = 512 * 1024;
}  // namespace

// --- the region ----------------------------------------------------------------------------------------------------------------------------

bool Region::take(uint64_t bytes, uint64_t* at) {
    if (bytes == 0 || bytes > is_.bytes) return false;
    bytes = whole(bytes);
    {
        std::lock_guard<std::mutex> g(lock_);
        // Two-ended: a large piece is cut from the end of the highest room that fits, a small one from
        // the front of the lowest, so each size churns in its own end of the region
        const bool large = bytes >= kLargePiece;
        auto found = free_.end();
        for (auto i = free_.begin(); i != free_.end(); ++i) {
            if (i->second < bytes) continue;
            if (!large) {
                found = i;
                break;
            }
            if (found == free_.end() || i->first > found->first) found = i;
        }
        if (found == free_.end()) return false;
        const uint64_t block = found->first, room = found->second;
        free_.erase(found);
        const uint64_t from = large ? block + room - bytes : block;
        if (room != bytes) free_[large ? block : from + bytes] = room - bytes;
        *at = from;
    }
    memset(is_.at + *at, 0, size_t(bytes));
    return true;
}
void Region::give(uint64_t at, uint64_t bytes) {
    bytes = whole(bytes);
    std::lock_guard<std::mutex> g(lock_);
    auto it = free_.emplace(at, bytes).first;
    const auto next = std::next(it);
    if (next != free_.end() && it->first + it->second == next->first) it->second += next->second, free_.erase(next);
    if (it == free_.begin()) return;
    const auto before = std::prev(it);
    if (before->first + before->second == it->first) before->second += it->second, free_.erase(it);
}
uint64_t Region::left() {
    std::lock_guard<std::mutex> g(lock_);
    uint64_t sum = 0;
    for (const auto& f : free_) sum += f.second;
    return sum;
}

// --- a process that asks ---------------------------------------------------------------------------------------------------------------------

Served::~Served() {
    // (the device first: its queue is done with the memory then. The process's own mapping of it is gone by now)
    const bool stuck = driver_ != nullptr && driver_->stuck();
    driver_ = nullptr;
    if (stuck) return;
    for (const auto& [id, p] : pieces_) region_.give(p.at, p.bytes);
}

bool Served::play(const void* words, uint64_t count, uint64_t out[2], std::string* answer) {
    stream_.take(words, size_t(count));
    out[0] = driver_->play({&stream_}, answer) ? 1 : 0;
    return true;
}

bool Served::answer(Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, Mapper& mapper, uint64_t out[2], std::string* answer, std::string* why) {
    auto refuse = [&](const std::string& w) { return *why = w, false; };
    answer->clear();
    out[0] = out[1] = 0;
    if (what == Ask::kOpen) {
        if (count != 1 || in[0] != kWireVersion) return refuse("another version of the engine");
        if (driver_ != nullptr) return refuse("opened twice");
        driver_ = openDriver(get_, region_.is(), why);
        if (driver_ == nullptr) return false;
        Hello h{};
        h.caps = driver_->caps();
        strncpy(h.device, driver_->device(), sizeof h.device - 1);
        answer->assign(reinterpret_cast<const char*>(&h), sizeof h);
        return true;
    }
    if (driver_ == nullptr) return refuse("a call before the first");
    switch (what) {
    case Ask::kAllocate: {
        if (count != 1) return refuse("memory asked for in no size");
        // (half of it at most: the window server draws in the same region)
        // The window server's bursts want more than half of a region the vendor's gralloc caps small
        // (Adreno 830: ENOENT above 384 MB), so the per-process cap is the whole region unless
        // DARWIN_VULKAN_PROCESS_MB names one in MB.
        static const uint64_t asked = [] {
            const char* s = getenv("DARWIN_VULKAN_PROCESS_MB");
            const uint64_t mb = s != nullptr ? strtoull(s, nullptr, 0) : 0;
            return mb << 20;
        }();
        const uint64_t cap = asked != 0 && asked < region_.is().bytes ? asked : region_.is().bytes;
        if (in[0] > cap || held_ > cap - in[0]) return refuse(std::to_string(in[0]) + " bytes for a process that holds " + std::to_string(held_));
        Piece p{0, in[0], 0};
        if (!region_.take(p.bytes, &p.at)) return refuse("no room for " + std::to_string(p.bytes) + " bytes, " + std::to_string(region_.left()) + " are left");
        if (!mapper.map(p.at, whole(p.bytes), &p.address)) {
            region_.give(p.at, p.bytes);
            return refuse("memory not mapped into the process");
        }
        const uint32_t id = driver_->adopt(p.at, p.bytes);
        if (id == 0) {
            if (mapper.unmap(p.at, whole(p.bytes), p.address)) region_.give(p.at, p.bytes);
            return refuse("memory the driver does not take");
        }
        pieces_[id] = p;
        held_ += p.bytes;
        out[0] = id, out[1] = p.address;
        return true;
    }
    case Ask::kRelease: {
        const auto it = count == 1 && in[0] <= UINT32_MAX ? pieces_.find(uint32_t(in[0])) : pieces_.end();
        if (it == pieces_.end()) return refuse("memory given back that it does not have");
        const Piece p = it->second;
        driver_->release(it->first);
        pieces_.erase(it);
        held_ -= p.bytes;
        if (!mapper.unmap(p.at, whole(p.bytes), p.address)) return refuse("memory not taken out of the process: it stays its own");
        if (!driver_->stuck()) region_.give(p.at, p.bytes);
        return true;
    }
    case Ask::kPlay:
        if (bytes == 0 || bytes % 8 != 0) return refuse("a stream of " + std::to_string(bytes) + " bytes");
        return play(data, bytes / 8, out, answer);
    case Ask::kPlayThere: {
        const auto it = count == 3 && in[0] <= UINT32_MAX ? pieces_.find(uint32_t(in[0])) : pieces_.end();
        if (it == pieces_.end()) return refuse("a stream in memory it does not have");
        const Piece& p = it->second;
        if (in[1] % 8 != 0 || in[1] > p.bytes || in[2] == 0 || in[2] > (p.bytes - in[1]) / 8) return refuse("a stream outside its memory");
        return play(region_.is().at + p.at + in[1], in[2], out, answer);
    }
    default: return refuse("call " + std::to_string(uint32_t(what)) + "?");
    }
}

// --- whether it works -------------------------------------------------------------------------------------------------------------------------

bool regionWorks(void* get, const Given& region, std::string* device, std::string* why) {
    constexpr uint64_t kHalf = 65536, kWords = kHalf / 4;
    if (region.bytes < 2 * kHalf) return *why = "a region of " + std::to_string(region.bytes) + " bytes", false;
    std::unique_ptr<Driver> d = openDriver(get, region, why);
    if (d == nullptr) return false;
    *device = d->device();
    const uint32_t memory = d->adopt(0, 2 * kHalf);
    if (memory == 0) return *why = *device + " makes no buffer over the region", false;
    auto* from = reinterpret_cast<volatile uint32_t*>(region.at);
    volatile uint32_t* to = from + kWords;
    // Each round the processor writes one half and reads the other, so that its caches hold lines of both when the GPU copies
    // the first into the second: with stale lines on either side some round comes out wrong.
    uint32_t wrong = 0;
    for (uint32_t round = 0; round < 8 && wrong == 0; round++) {
        const uint32_t seed = 0x9e3779b9u * (round + 1);
        uint32_t sum = 0;
        for (uint32_t i = 0; i < kWords; i++) from[i] = seed ^ i, sum += to[i];
        std::atomic_thread_fence(std::memory_order_seq_cst);
        Stream s;
        s.add(Op::kCopy, CopyRecord{Place{memory, 0, 0}, Place{memory, 0, kHalf}, kHalf});
        if (!d->play({&s}, why)) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        wrong = 0;
        for (uint32_t i = 0; i < kWords; i++) wrong += to[i] != (seed ^ i);
        (void)sum;
    }
    d->release(memory);
    memset(region.at, 0, 2 * kHalf);
    return wrong == 0 || (*why = std::string(d->device()) + " and the processor do not see each other's writes: " + std::to_string(wrong) + " words of " + std::to_string(kWords) + " are old", false);
}

}  // namespace arcturus::engine::vulkan

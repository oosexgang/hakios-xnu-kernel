// SPDX-License-Identifier: MIT
#include "vulkan/driver/compiled.hpp"

#include <cstring>

namespace arcturus::engine::vulkan {

namespace {
struct Head {
    char magic[8];
    uint64_t bytes, sum;
};
constexpr char kMagic[8] = {'A', 'R', 'V', 'K', 'P', 'I', 'P', '1'};

uint64_t sumOf(const uint8_t* at, size_t bytes) {
    uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a's
    for (size_t i = 0; i < bytes; i++) h = (h ^ at[i]) * 0x100000001b3ull;
    return h;
}
}  // namespace

std::vector<uint8_t> Compiled::have(uint64_t* number) {
    std::lock_guard<std::mutex> g(lock_);
    if (number != nullptr) *number = number_;
    return bytes_;
}
void Compiled::keep(std::vector<uint8_t> bytes) {
    std::lock_guard<std::mutex> g(lock_);
    if (bytes == bytes_) return;
    bytes_ = std::move(bytes);
    number_++;
    changed_.notify_all();
}
void Compiled::waitPast(uint64_t number) {
    std::unique_lock<std::mutex> g(lock_);
    changed_.wait(g, [&] { return number_ > number; });
}

std::vector<uint8_t> Compiled::file() {
    const std::vector<uint8_t> all = have();
    Head h{{}, all.size(), sumOf(all.data(), all.size())};
    memcpy(h.magic, kMagic, sizeof h.magic);
    std::vector<uint8_t> f(sizeof h + all.size());
    memcpy(f.data(), &h, sizeof h);
    if (!all.empty()) memcpy(f.data() + sizeof h, all.data(), all.size());
    return f;
}
bool Compiled::take(const std::vector<uint8_t>& file) {
    Head h;
    if (file.size() < sizeof h) return false;
    memcpy(&h, file.data(), sizeof h);
    const uint8_t* at = file.data() + sizeof h;
    const size_t bytes = file.size() - sizeof h;
    if (memcmp(h.magic, kMagic, sizeof kMagic) != 0 || h.bytes != bytes || h.sum != sumOf(at, bytes)) return false;
    keep(std::vector<uint8_t>(at, at + bytes));
    return true;
}

}  // namespace arcturus::engine::vulkan

// SPDX-License-Identifier: MIT
//
// A Link whose driver is in another process (wire.hpp).
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "vulkan/wire.hpp"

namespace arcturus::engine::vulkan {

namespace {

class Remote final : public Link {
public:
    explicit Remote(std::unique_ptr<Wire> wire) : wire_(std::move(wire)) {}
    ~Remote() override {
        if (there_.at != nullptr) release(there_.memory);
    }

    bool open(std::string* why) {
        const uint64_t version = kWireVersion;
        uint64_t out[2];
        size_t bytes = sizeof hello_;
        if (!wire_->ask(Ask::kOpen, &version, 1, nullptr, 0, out, &hello_, &bytes)) return *why = "the phone's Vulkan driver was not opened (darwin-gpud's log says why)", false;
        if (bytes != sizeof hello_) return *why = "darwin-gpud speaks another version of this engine", false;
        hello_.device[sizeof hello_.device - 1] = 0;
        return true;
    }

    const Caps& caps() const override { return hello_.caps; }
    const char* device() const override { return hello_.device; }
    bool sharesAddresses() const override { return false; }

    void* allocate(uint64_t bytes, uint32_t* memory) override {
        uint64_t out[2] = {};
        size_t none = 0;
        if (!wire_->ask(Ask::kAllocate, &bytes, 1, nullptr, 0, out, nullptr, &none)) return nullptr;
        *memory = uint32_t(out[0]);
        return reinterpret_cast<void*>(uintptr_t(out[1]));
    }
    void release(uint32_t memory) override {
        const uint64_t in = memory;
        uint64_t out[2];
        size_t none = 0;
        wire_->ask(Ask::kRelease, &in, 1, nullptr, 0, out, nullptr, &none);
    }

    bool drawing(const std::vector<uint32_t>& surfaces, uint32_t number) override { return wire_->drawing(surfaces, number); }
    void drawn(uint32_t number) override { wire_->drawn(number); }

    bool play(const std::vector<const Stream*>& streams, std::string* why) override {
        std::lock_guard<std::mutex> g(lock_);
        size_t words = 0;
        for (const Stream* s : streams) words += s->size();
        if (words == 0) return true;
        const bool along = 8 * words <= kWireMost;
        if (along) {
            packed_.resize(words);
        } else if (words > there_.words) {
            // (half as much again as is needed: the next long one is about as long)
            if (there_.at != nullptr) release(there_.memory);
            there_ = {};
            const size_t room = words + words / 2;
            there_.at = static_cast<uint64_t*>(allocate(8 * room, &there_.memory));
            if (there_.at == nullptr) return *why = "no memory for a stream of " + std::to_string(8 * words) + " bytes", false;
            there_.words = room;
        }
        uint64_t* at = along ? packed_.data() : there_.at;
        for (const Stream* s : streams) {
            if (s->size() != 0) memcpy(at, s->words().data(), 8 * s->size());
            at += s->size();
        }
        const uint64_t where[3] = {there_.memory, 0, words};
        uint64_t out[2] = {};
        char said[256];
        size_t length = sizeof said;
        const bool there = along ? wire_->ask(Ask::kPlay, nullptr, 0, packed_.data(), 8 * words, out, said, &length)
                                 : wire_->ask(Ask::kPlayThere, where, 3, nullptr, 0, out, said, &length);
        if (there && out[0] == 1) return true;
        *why = there ? std::string(said, std::min(length, sizeof said)) : "darwin-gpud took no stream: it is gone, or refused the call";
        return false;
    }

private:
    std::unique_ptr<Wire> wire_;
    Hello hello_{};
    std::mutex lock_;                  // of the two places a stream is put together in
    std::vector<uint64_t> packed_;
    struct {
        uint64_t* at = nullptr;
        uint32_t memory = 0;
        size_t words = 0;
    } there_;
};

}  // namespace

std::unique_ptr<Link> openRemote(std::unique_ptr<Wire> wire, std::string* why) {
    if (wire == nullptr) return nullptr;
    auto r = std::make_unique<Remote>(std::move(wire));
    if (!r->open(why)) return nullptr;
    return r;
}

}  // namespace arcturus::engine::vulkan

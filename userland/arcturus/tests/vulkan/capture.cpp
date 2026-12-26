// What a device is given to do, written down as it is done (vulkan/driver/replay.hpp).
//
// SPDX-License-Identifier: MIT
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include <cstdio>
#include <mutex>

#include "tests/vulkan/driver.hpp"
#include "tests/vulkan/state.hpp"
#include "vulkan/device.hpp"
#include "vulkan/driver/replay.hpp"

namespace arcturus::engine::vulkan::test {

namespace {

class Capture;
Capture* gCapture = nullptr;

class Capture final : public Link {
public:
    Capture(std::unique_ptr<Link> to, FILE* f) : to_(std::move(to)), file_(f) {
        fwrite(&kTryMagic, sizeof kTryMagic, 1, file_);
        gCapture = this;
    }
    ~Capture() override {
        gCapture = nullptr;
        fclose(file_);
    }
    const Caps& caps() const override { return to_->caps(); }
    const char* device() const override { return to_->device(); }
    bool sharesAddresses() const override { return false; }
    void* allocate(uint64_t bytes, uint32_t* memory) override {
        std::lock_guard<std::mutex> g(lock_);
        auto* at = static_cast<uint8_t*>(to_->allocate(bytes, memory));
        if (at == nullptr) return nullptr;
        memory_[*memory] = {at, std::vector<uint8_t>(size_t(bytes))};
        put({Item::kAllocate, *memory, 0, bytes}, nullptr);
        return at;
    }
    void release(uint32_t memory) override {
        std::lock_guard<std::mutex> g(lock_);
        memory_.erase(memory);
        put({Item::kRelease, memory, 0, 0}, nullptr);
        to_->release(memory);
    }
    bool play(const std::vector<const Stream*>& streams, std::string* why) override {
        std::lock_guard<std::mutex> g(lock_);
        Stream all;
        for (const Stream* s : streams) all.append(*s);
        changes(Item::kWrite);
        if (countsLanes(all)) put({Item::kLanes, caps().lanes, 0, 0}, nullptr);
        put({Item::kPlay, 0, 0, 8 * all.size()}, all.words().data());
        const bool ok = to_->play(streams, why);
        changes(Item::kExpect);
        return ok;
    }
    void scene(const char* name) {
        std::lock_guard<std::mutex> g(lock_);
        put({Item::kScene, 0, 0, strlen(name)}, name);
    }

private:
    struct Memory {
        uint8_t* at;
        std::vector<uint8_t> was;   // as the file has it so far
    };
    // whether what comes of a kernel here depends on how many lanes a SIMD-group has: any operation of one but a quad's
    bool countsLanes(const Stream& s) {
        for (size_t at = 0; at < s.size();) {
            Record r;
            memcpy(&r, &s.words()[at], sizeof r);
            if (r.op == Op::kShader) {
                ShaderRecord shader;
                ShaderUses uses;
                memcpy(&shader, &s.words()[at + 1], sizeof shader);
                memcpy(&uses, shader.uses, sizeof uses);
                const uint32_t operations = uses.needs >> 16;
                if (operations == 1 || (operations & ~0x81u) != 0) return true;
            }
            at += r.bytes / 8;
        }
        return false;
    }
    void put(const Item& i, const void* data) {
        static const uint64_t zero = 0;
        fwrite(&i, sizeof i, 1, file_);
        if (data == nullptr || i.bytes == 0) return;
        fwrite(data, 1, size_t(i.bytes), file_);
        fwrite(&zero, 1, size_t(-i.bytes & 7), file_);
    }
    // what is no longer as the file has it, by runs with less than 64 bytes of the same between them
    void changes(Item::What what) {
        for (auto& [id, m] : memory_) {
            const size_t bytes = m.was.size() / 4 * 4;
            if (memcmp(m.at, m.was.data(), m.was.size()) == 0) continue;
            for (size_t at = 0; at < bytes;) {
                if (memcmp(m.at + at, m.was.data() + at, 4) == 0) {
                    at += 4;
                    continue;
                }
                size_t end = at + 4;
                for (size_t n = end; n < bytes && n < end + 64; n += 4) {
                    if (memcmp(m.at + n, m.was.data() + n, 4) != 0) end = n + 4;
                }
                memcpy(m.was.data() + at, m.at + at, end - at);
                put({what, id, at, end - at}, m.was.data() + at);
                at = end;
            }
        }
    }

    std::unique_ptr<Link> to_;
    FILE* file_;
    std::mutex lock_;
    std::map<uint32_t, Memory> memory_;
};

}  // namespace

std::unique_ptr<Transport> openCapture(const char* path, std::string* why) {
    Device least;
    least.uniformAlign = least.storageAlign = 256;
    least.anyFormat = least.demote = least.subgroups = least.extras = least.storesBgra = false;
    least.lanes = 16;
    setDevice(least);
    FILE* f = std::fopen(path, "wb");
    if (f == nullptr) return *why = std::string(path) + " cannot be written", nullptr;
    std::unique_ptr<Link> link = openDriver(driver(), true, why);
    if (link == nullptr) return std::fclose(f), nullptr;
    return vulkan::openDevice(std::make_unique<Capture>(std::move(link), f));
}
void scene(const char* name) {
    if (gCapture != nullptr) gCapture->scene(name);
}

}  // namespace arcturus::engine::vulkan::test
#endif

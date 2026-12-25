// SPDX-License-Identifier: MIT
#include "vulkan/driver/replay.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

namespace arcturus::engine::vulkan {

namespace {

float ofHalf(uint32_t h) {
    const uint32_t e = h >> 10 & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? (m != 0 ? NAN : INFINITY) : std::ldexp(float(m + 1024), int(e) - 25);
    return (h & 0x8000) != 0 ? -v : v;
}
bool close(float a, float b, float by) { return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= by * std::fmax(1.0f, std::fabs(b)); }

// Nothing says what the words are of: they are close when they are as bytes of a colour, as halves or as one float
bool near(uint32_t a, uint32_t b) {
    bool bytes = true;
    for (uint32_t s = 0; s < 32; s += 8) bytes = bytes && std::abs(int(a >> s & 255) - int(b >> s & 255)) <= 2;
    if (bytes || (close(ofHalf(a & 0xffff), ofHalf(b & 0xffff), 4e-3f) && close(ofHalf(a >> 16), ofHalf(b >> 16), 4e-3f))) return true;
    float fa, fb;
    memcpy(&fa, &a, 4), memcpy(&fb, &b, 4);
    return close(fa, fb, 1e-4f);
}

// A driver's own device whose memory is parts of a region, as it is for a program's (Served)
class OverRegion final : public Link {
public:
    OverRegion(std::unique_ptr<Driver> d, Region& r) : driver_(std::move(d)), region_(r) {}
    ~OverRegion() override {
        const bool stuck = driver_->stuck();
        driver_ = nullptr;
        for (const auto& [id, m] : memory_) {
            if (!stuck) region_.give(m.at, m.bytes);
        }
    }
    const Caps& caps() const override { return driver_->caps(); }
    const char* device() const override { return driver_->device(); }
    bool sharesAddresses() const override { return false; }
    void* allocate(uint64_t bytes, uint32_t* memory) override {
        Part m{0, bytes};
        if (!region_.take(bytes, &m.at)) return nullptr;
        if ((*memory = driver_->adopt(m.at, bytes)) == 0) return region_.give(m.at, bytes), nullptr;
        memory_[*memory] = m;
        return region_.is().at + m.at;
    }
    void release(uint32_t memory) override {
        const auto it = memory_.find(memory);
        if (it == memory_.end()) return;
        driver_->release(memory);
        if (!driver_->stuck()) region_.give(it->second.at, it->second.bytes);
        memory_.erase(it);
    }
    bool play(const std::vector<const Stream*>& streams, std::string* why) override { return driver_->play(streams, why); }

private:
    struct Part {
        uint64_t at, bytes;
    };
    std::unique_ptr<Driver> driver_;
    Region& region_;
    std::map<uint32_t, Part> memory_;
};

}  // namespace

std::unique_ptr<Link> openOverRegion(void* get, Region& region, std::string* why) {
    std::unique_ptr<Driver> d = openDriver(get, region.is(), why);
    if (d == nullptr) return nullptr;
    return std::make_unique<OverRegion>(std::move(d), region);
}

bool replay(const std::vector<uint8_t>& file, Link& link, const std::function<void(const Verdict&)>& said, std::string* why) {
    struct Memory {
        uint8_t* at;
        uint64_t bytes;
        uint32_t here;   // its number on this link
    };
    std::map<uint32_t, Memory> memory;
    Verdict v;
    bool ok = true;
    auto bad = [&](const char* what) { return *why = what, ok = false; };
    auto tell = [&] {
        if (!v.scene.empty()) said(v);
        v = {};
    };
    size_t at = 8;
    uint64_t magic = 0;
    if (file.size() >= 8) memcpy(&magic, file.data(), 8);
    if (magic != kTryMagic) return bad("no file of scenes, or another version's");
    while (ok && at != file.size()) {
        Item i;
        if (file.size() - at < sizeof i) return bad("the file ends in the middle");
        memcpy(&i, file.data() + at, sizeof i);
        at += sizeof i;
        const uint64_t bytes = i.what == Item::kAllocate || i.what == Item::kRelease || i.what == Item::kLanes ? 0 : i.bytes;
        if (bytes > file.size() - at || (bytes + 7) / 8 * 8 > file.size() - at) return bad("the file ends in the middle");
        const uint8_t* data = file.data() + at;
        at += size_t((bytes + 7) / 8 * 8);
        const auto it = memory.find(i.memory);
        const bool inside = it != memory.end() && i.offset <= it->second.bytes && bytes <= it->second.bytes - i.offset;
        switch (i.what) {
        case Item::kScene:
            tell();
            v.scene.assign(reinterpret_cast<const char*>(data), size_t(bytes));
            break;
        case Item::kLanes:
            if (i.memory != link.caps().lanes) v.lanes = i.memory;
            break;
        case Item::kAllocate: {
            Memory m{nullptr, i.bytes, 0};
            if (it != memory.end()) return bad("memory made twice");
            if ((m.at = static_cast<uint8_t*>(link.allocate(i.bytes, &m.here))) == nullptr) bad("no memory left for the scenes");
            // (a driver numbers what it is asked for in order, so that a stream names here what it named there)
            else if (memory[i.memory] = m, m.here != i.memory) bad("memory numbered otherwise than where the file was made");
            break;
        }
        case Item::kRelease:
            if (it == memory.end()) return bad("memory given back that there is not");
            link.release(it->second.here);
            memory.erase(it);
            break;
        case Item::kWrite:
            if (!inside) return bad("a write outside its memory");
            memcpy(it->second.at + i.offset, data, size_t(bytes));
            break;
        case Item::kPlay: {
            Stream s;
            s.take(data, size_t(bytes / 8));
            std::string w;
            if (!link.play({&s}, &w) && v.refused.empty()) v.refused = w;
            break;
        }
        case Item::kExpect: {
            if (!inside || i.offset % 4 != 0 || bytes % 4 != 0) return bad("something expected outside its memory");
            uint8_t* got = it->second.at + i.offset;
            for (uint64_t n = 0; n < bytes; n += 4) {
                uint32_t a, b;
                memcpy(&a, got + n, 4), memcpy(&b, data + n, 4);
                v.words++;
                if (a == b || v.lanes != 0) continue;
                if (near(a, b)) {
                    v.near++;
                } else if (v.far++ == 0) {
                    char text[96];
                    snprintf(text, sizeof text, "%08x and not %08x, %llu bytes into memory %u", a, b, (unsigned long long)(i.offset + n), i.memory);
                    v.first = text;
                }
            }
            memcpy(got, data, size_t(bytes));   // (what comes next was written down from there)
            break;
        }
        default: return bad("the file has something in it this version does not know");
        }
    }
    if (ok) tell();
    for (const auto& [there, m] : memory) link.release(m.here);
    return ok;
}

}  // namespace arcturus::engine::vulkan

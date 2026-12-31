// shader_cache.hpp: compiled stages and kernels as files.
#include "compiler/shader_cache.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>

namespace arcturus::engine {
namespace {

constexpr uint32_t kStageMagic = 0x33434d48;    // "HMC3"
constexpr uint32_t kKernelMagic = 0x324b4d48;   // "HMK2"
constexpr size_t kSumBytes = 8;                 // the file's end: the sum of all before it

uint64_t sumOf(const char* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ uint8_t(p[i])) * 0x100000001b3ull;
    return h;
}

struct Writer {
    std::string out;
    void raw(const void* p, size_t n) {
        if (n != 0) out.append(static_cast<const char*>(p), n);
    }
    void u32(uint32_t v) { raw(&v, 4); }
    void str(const std::string& v) { u32(uint32_t(v.size())), raw(v.data(), v.size()); }
    void words(const std::vector<uint32_t>& v) { u32(uint32_t(v.size())), raw(v.data(), v.size() * 4); }
    void resources(const std::vector<Resource>& v) {
        u32(uint32_t(v.size()));
        for (const Resource& r : v) {
            u32(uint32_t(r.kind)), u32(r.index), u32(r.sizeBytes);
            const uint8_t flags[8] = {r.read, r.write, r.irWrite, r.textureDim, r.textureArray, r.element, r.nullTexture, r.inlineSampler};
            raw(flags, sizeof(flags));
            str(r.typeName);
            u32(r.argbufSet), u32(r.argbufOffset);
        }
    }
    void samplers(const std::vector<std::pair<uint32_t, Sampler>>& v) {
        u32(uint32_t(v.size()));
        for (const auto& s : v) u32(s.first), raw(&s.second, sizeof(s.second));
    }
    std::string done() {
        const uint64_t sum = sumOf(out.data(), out.size());
        raw(&sum, kSumBytes);
        return std::move(out);
    }
};

struct Reader {
    const char* p;
    const char* end;
    bool ok = true;
    explicit Reader(const std::string& bytes) : p(bytes.data()), end(bytes.data() + bytes.size()) {
        uint64_t sum = 0;
        if (bytes.size() < kSumBytes) {
            ok = false, end = p;
            return;
        }
        end -= kSumBytes;
        memcpy(&sum, end, kSumBytes);
        ok = sum == sumOf(p, size_t(end - p));
    }
    void raw(void* dst, size_t n) {
        if (!ok || size_t(end - p) < n) {
            ok = false;
            return;
        }
        if (n != 0) memcpy(dst, p, n);
        p += n;
    }
    uint32_t u32() { uint32_t v = 0; raw(&v, 4); return v; }
    // a count of things that take at least LEAST bytes each in what follows: 0, and the file refused, when what is left
    // cannot hold that many (a count is believed only after this: a vector resized to four billion words is the process
    // gone)
    uint32_t count(size_t least) {
        const uint32_t n = u32();
        if (!ok || uint64_t(n) * least > uint64_t(end - p)) {
            ok = false;
            return 0;
        }
        return n;
    }
    std::string str() {
        std::string v(count(1), '\0');
        raw(v.data(), v.size());
        return v;
    }
    std::vector<uint32_t> words() {
        std::vector<uint32_t> v(count(4));
        raw(v.data(), v.size() * 4);
        return v;
    }
    std::vector<Resource> resources() {
        std::vector<Resource> v(count(4 * 3 + 8 + 4 + 4 * 2));   // (kind, index, size, the flags, the type's name, the set and offset)
        for (Resource& r : v) {
            const uint32_t kind = u32();
            if (kind > uint32_t(Resource::kSampler)) ok = false;
            r.kind = ok ? Resource::Kind(kind) : Resource::kConstantBuffer;
            r.index = u32(), r.sizeBytes = u32();
            uint8_t flags[8] = {};
            raw(flags, sizeof(flags));
            r.read = flags[0], r.write = flags[1], r.irWrite = flags[2], r.textureDim = flags[3];
            r.textureArray = flags[4], r.element = flags[5], r.nullTexture = flags[6], r.inlineSampler = flags[7];
            r.typeName = str();
            r.argbufSet = u32(), r.argbufOffset = u32();
        }
        return v;
    }
    std::vector<std::pair<uint32_t, Sampler>> samplers() {
        std::vector<std::pair<uint32_t, Sampler>> v(count(4 + sizeof(Sampler)));
        for (auto& s : v) s.first = u32(), raw(&s.second, sizeof(s.second));
        return v;
    }
    bool done() const { return ok && p == end; }
};

// whether what is read back holds to what the compiler's own fills refuse past (fillKernel, fillStage) and to what the
// draw or the dispatch then indexes by its counts
bool withinLimits(const Kernel& k, size_t words) {
    const uint64_t bytes = 4ull * words;
    return k.numUboRanges <= kMaxUboRanges && k.numTextureSlots <= kMaxTextureSlots && k.numBufs <= kMaxBufs && 128ull * k.instrlen <= bytes &&
           k.constantDataOffset % 4 == 0 && uint64_t(k.constantDataOffset) + k.constantDataSize <= bytes;
}
bool withinLimits(const Stage& s, size_t words) {
    return s.kind <= kStageFragment && s.numInputs <= kMaxStageInputs && s.numOutputs <= kMaxStageOutputs && s.numColorOutputs <= kMaxColorOutputs &&
           s.numSamplerPrefetch <= kMaxSamplerPrefetch && withinLimits(s.k, words);
}

void own(Kernel& k, const std::vector<uint32_t>& words, const std::vector<uint32_t>& immediates, const std::string& name) {
    k.words = words.data();
    k.numWords = uint32_t(words.size());
    k.immediates = immediates.empty() ? nullptr : immediates.data();
    k.numImmediates = uint32_t(immediates.size());
    k.name = name.c_str();
    k.source = "";
}

}  // namespace

void ownKernel(CompiledStage& s) { own(s.stage.k, s.words, s.immediates, s.name); }
void ownKernel(CompiledKernel& k) { own(k.kernel, k.words, k.immediates, k.name); }

std::string cacheBytes(const CompiledStage& s) {
    Writer w;
    w.u32(kStageMagic);
    w.raw(&s.stage, sizeof(s.stage));
    w.words(s.words);
    w.words(s.immediates);
    w.resources(s.resources);
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    w.samplers(s.inlineSamplers);
    w.u32(s.iboBase);
    w.u32(s.writesMemory ? 1 : 0);
    w.str(s.name);
    w.str(s.listing);
    return w.done();
}

std::unique_ptr<CompiledStage> stageOfCache(const std::string& bytes) {
    Reader r(bytes);
    if (r.u32() != kStageMagic) return nullptr;
    auto s = std::make_unique<CompiledStage>();
    r.raw(&s->stage, sizeof(s->stage));
    s->words = r.words();
    s->immediates = r.words();
    s->resources = r.resources();
    s->varyingNames.resize(r.count(4));
    for (std::string& v : s->varyingNames) v = r.str();
    s->inlineSamplers = r.samplers();
    s->iboBase = r.u32();
    s->writesMemory = r.u32() != 0;
    s->name = r.str();
    s->listing = r.str();
    if (!r.done() || !withinLimits(s->stage, s->words.size())) return nullptr;
    ownKernel(*s);
    return s;
}

std::string cacheBytes(const CompiledKernel& k) {
    Writer w;
    w.u32(kKernelMagic);
    w.raw(&k.kernel, sizeof(k.kernel));
    w.words(k.words);
    w.words(k.immediates);
    w.resources(k.resources);
    w.samplers(k.inlineSamplers);
    w.u32(k.threadgroupBytes);
    w.u32(k.hasThreadgroupArg ? 1 : 0);
    w.u32(k.threadgroupArgBase);
    w.u32(k.numThreadgroupArgs);
    w.u32(k.threadgroupBasesUbo);
    w.words(k.runtimeAddressBindings);
    w.u32(k.asksDispatchSize ? 1 : 0);
    w.str(k.name);
    w.str(k.listing);
    return w.done();
}

std::unique_ptr<CompiledKernel> kernelOfCache(const std::string& bytes) {
    Reader r(bytes);
    if (r.u32() != kKernelMagic) return nullptr;
    auto k = std::make_unique<CompiledKernel>();
    r.raw(&k->kernel, sizeof(k->kernel));
    k->words = r.words();
    k->immediates = r.words();
    k->resources = r.resources();
    k->inlineSamplers = r.samplers();
    k->threadgroupBytes = r.u32();
    k->hasThreadgroupArg = r.u32() != 0;
    k->threadgroupArgBase = r.u32();
    k->numThreadgroupArgs = r.u32();
    k->threadgroupBasesUbo = r.u32();
    k->runtimeAddressBindings = r.words();
    k->asksDispatchSize = r.u32() != 0;
    k->name = r.str();
    k->listing = r.str();
    if (!r.done() || !withinLimits(k->kernel, k->words.size())) return nullptr;
    ownKernel(*k);
    return k;
}

bool cacheFileWrite(const std::string& path, const std::string& bytes) {
    // (a name of this thread's own: two threads may compile the same function at once, and each renames whole files)
    const std::string tmp = path + "." + std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return false;
    bool written = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    written = fclose(f) == 0 && written;   // (what stdio still held is written here: a full disk is told of here)
    if (written && rename(tmp.c_str(), path.c_str()) == 0) return true;
    remove(tmp.c_str());
    return false;
}

std::string cacheFileRead(const std::string& path, bool trusted) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return {};
    struct stat st;
    if (!trusted && (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
                     (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
        fclose(f);
        return {};
    }
    std::string data;
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data.append(chunk, n);
    fclose(f);
    return data;
}

}  // namespace arcturus::engine

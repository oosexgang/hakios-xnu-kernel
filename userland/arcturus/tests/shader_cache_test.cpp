// A compiled stage and a compiled kernel as files (compiler/shader_cache.hpp): what is written is what is read, and nothing else
// is read as one. No compiler is needed for it: the ones here are made by hand.
#include "compiler/shader_cache.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include "test.hpp"

using namespace arcturus::engine;

namespace {
Resource texture() {
    Resource r{};
    r.kind = Resource::kTexture;
    r.index = 3, r.read = true, r.textureDim = kTexDim2D, r.element = kElemFloat;
    r.typeName = "texture2d<half, sample>";
    r.argbufSet = 2, r.argbufOffset = 24;
    return r;
}
void aStage(CompiledStage& s) {
    s.stage.kind = kStageFragment;
    s.stage.k.instrlen = 1;
    s.words.assign(32, 0x12345678);
    s.immediates = {1, 2, 3};
    s.resources = {texture()};
    s.varyingNames = {"color", "", "place"};
    s.inlineSamplers.emplace_back(17, Sampler{});
    s.iboBase = 4, s.writesMemory = false;
    s.name = "a_fragment", s.listing = "end\n";
    ownKernel(s);
}
void aKernel(CompiledKernel& k) {
    k.kernel.instrlen = 1;
    k.words.assign(32, 7);
    k.resources = {texture(), texture()};
    k.threadgroupBytes = 64, k.hasThreadgroupArg = true, k.threadgroupArgBase = 48, k.numThreadgroupArgs = 2, k.threadgroupBasesUbo = 5;
    k.runtimeAddressBindings = {1, 9}, k.asksDispatchSize = true;
    k.name = "a_kernel";
    ownKernel(k);
}
// the bytes with their sum made right again, as one would who means to be believed
std::string resealed(std::string b) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i + 8 < b.size(); i++) h = (h ^ uint8_t(b[i])) * 0x100000001b3ull;
    memcpy(&b[b.size() - 8], &h, 8);
    return b;
}
}  // namespace

TEST(shader_cache_gives_back_what_it_was_given) {
    CompiledStage s;
    aStage(s);
    std::unique_ptr<CompiledStage> t = stageOfCache(cacheBytes(s));
    CHECK(t != nullptr);
    if (t != nullptr) {
        CHECK(t->words == s.words && t->immediates == s.immediates && t->varyingNames == s.varyingNames);
        CHECK_EQ(t->resources.size(), size_t(1));
        CHECK(t->resources[0].kind == Resource::kTexture && t->resources[0].typeName == s.resources[0].typeName);
        CHECK_EQ(t->resources[0].argbufOffset, 24u);
        CHECK_EQ(t->inlineSamplers[0].first, 17u);
        CHECK(t->iboBase == 4 && !t->writesMemory && t->name == "a_fragment" && t->listing == "end\n");
        // its pointers are to itself, not to where the other lay
        CHECK(t->stage.k.words == t->words.data() && t->stage.k.immediates == t->immediates.data() && t->stage.k.name == t->name.c_str());
        CHECK_EQ(t->stage.k.numWords, 32u);
    }
    CompiledKernel k;
    aKernel(k);
    std::unique_ptr<CompiledKernel> l = kernelOfCache(cacheBytes(k));
    CHECK(l != nullptr);
    if (l != nullptr) {
        CHECK(l->words == k.words && l->runtimeAddressBindings == k.runtimeAddressBindings && l->resources.size() == 2);
        CHECK(l->threadgroupBytes == 64 && l->hasThreadgroupArg && l->threadgroupArgBase == 48 && l->numThreadgroupArgs == 2);
        CHECK_EQ(l->threadgroupBasesUbo, 5u);
        CHECK(l->asksDispatchSize);
        CHECK(l->kernel.words == l->words.data() && l->kernel.immediates == nullptr && l->kernel.name == l->name.c_str());
    }
    CHECK(kernelOfCache(cacheBytes(s)) == nullptr);    // (a stage is no kernel)
    CHECK(stageOfCache(cacheBytes(k)) == nullptr);
}

// The words go to the GPU as they are, where a wrong one hangs it: a file cut short or with one bit turned is none
TEST(shader_cache_believes_no_damaged_file) {
    CompiledStage s;
    aStage(s);
    const std::string whole = cacheBytes(s);
    CHECK(stageOfCache("") == nullptr);
    for (size_t n = 0; n < whole.size(); n++) CHECK(stageOfCache(whole.substr(0, n)) == nullptr);
    for (size_t i = 0; i < whole.size(); i++) {
        std::string b = whole;
        b[i] = char(b[i] ^ 0x10);
        CHECK(stageOfCache(b) == nullptr);
    }
    CHECK(stageOfCache(whole + '\0') == nullptr);
}

// One whose sum is right and whose counts are not (written by hand, or by a build with a fault): no count is believed past
// what follows it, and none past the driver's tables
TEST(shader_cache_believes_no_count_past_its_file_or_its_tables) {
    CompiledStage s;
    aStage(s);
    const std::string whole = cacheBytes(s);
    CHECK(stageOfCache(resealed(whole)) != nullptr);
    const uint32_t huge = 0xffffffffu;
    for (size_t at = 4 + sizeof(Stage); at + 4 + 8 <= whole.size(); at++) {
        std::string b = whole;
        memcpy(&b[at], &huge, 4);
        (void)stageOfCache(resealed(b));    // (a stage or none: what it must not do is run away with the memory)
    }
    std::string b = whole;
    memcpy(&b[4 + sizeof(Stage)], &huge, 4);
    CHECK(stageOfCache(resealed(b)) == nullptr);
    auto refused = [](void (*spoil)(CompiledStage&)) {
        CompiledStage t;
        aStage(t);
        spoil(t);
        return stageOfCache(cacheBytes(t)) == nullptr;
    };
    CHECK(refused([](CompiledStage& t) { t.stage.k.instrlen = 2; }));      // (more instructions than words)
    CHECK(refused([](CompiledStage& t) { t.stage.numOutputs = 255; }));
    CHECK(refused([](CompiledStage& t) { t.stage.numColorOutputs = 255; }));
    CHECK(refused([](CompiledStage& t) { t.stage.k.constantDataOffset = 128, t.stage.k.constantDataSize = 4; }));
    CHECK(refused([](CompiledStage& t) { t.resources[0].kind = Resource::Kind(99); }));
}

TEST(shader_cache_takes_a_file_only_its_owner_may_write) {
    char dir[] = "/tmp/shader-cache-test.XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string path = std::string(dir) + "/one.stage";
    CHECK(cacheFileRead(path, false).empty());
    CHECK(cacheFileWrite(path, "what a compiler made"));
    chmod(path.c_str(), 0644);
    CHECK(cacheFileRead(path, false) == "what a compiler made");
    chmod(path.c_str(), 0666);
    CHECK(cacheFileRead(path, false).empty());
    CHECK(cacheFileRead(path, true) == "what a compiler made");   // (an image's seed: nobody writes there)
    CHECK(!cacheFileWrite(std::string(dir) + "/no/such/one.stage", "x"));
    unlink(path.c_str());
    CHECK_EQ(rmdir(dir), 0);                                      // (nothing left beside it)
}

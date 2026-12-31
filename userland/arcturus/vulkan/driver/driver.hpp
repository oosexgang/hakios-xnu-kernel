// Whoever has the Vulkan driver: it takes a stream (vulkan/stream.hpp) and gives the driver what it says.
//
// SPDX-License-Identifier: MIT
//
// Nothing here knows the engine: it is built into the engine's own process where that has a driver to call, and into a
// daemon of the phone's own system (gsi/gpud) where it has not. A stream is checked as it is read, for the second may not
// trust who writes it. driver.cpp has the device and its things, play.cpp the work.
#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "vulkan/driver/compiled.hpp"
#include "vulkan/driver/vk.hpp"
#include "vulkan/shader.hpp"
#include "vulkan/stream.hpp"

namespace arcturus::engine::vulkan {

// Room taken out of large pieces of the driver's memory, which it lets a process have few of
class Heap {
public:
    struct Room {
        uint32_t piece = ~0u;
        uint64_t at = 0, bytes = 0;
        explicit operator bool() const { return piece != ~0u; }
    };
    struct Piece {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;   // over all of it, where the heap is of buffers
        uint8_t* at = nullptr;              // where it is mapped, likewise
        uint64_t bytes = 0;
        std::map<uint64_t, uint64_t> free;  // by place: how much
    };
    // BYTES at a multiple of ALIGN of a piece there is, or none
    Room take(uint64_t bytes, uint64_t align);
    void give(const Room& r);
    // (a place of a piece no longer there is the next one's)
    uint32_t add(Piece p);
    Piece& operator[](uint32_t n) { return pieces_[n]; }
    std::vector<Piece>& pieces() { return pieces_; }

private:
    std::vector<Piece> pieces_;
};

// Memory made before the driver was opened, for others to see too: what a stream's memory is then taken from (serve.hpp)
struct Given {
    uint8_t* at = nullptr;          // where this process has it; a whole 64 KB, as BYTES is
    uint64_t bytes = 0;
    void* hardwareBuffer = nullptr; // the AHardwareBuffer it is, or none: then it is taken by its address
    Compiled* compiled = nullptr;   // the pipelines every device here shares, or none
};

class Driver final : public Link {
public:
    explicit Driver(bool foreign, const Given& given = {}) : foreign_(foreign), given_(given) {}
    ~Driver() override;
    bool open(PFN_vkGetInstanceProcAddr get, void* library, std::string* why);
    // BYTES of what was given, from AT on, as memory with a number; 0: the driver would not
    uint32_t adopt(uint64_t at, uint64_t bytes);

    const Caps& caps() const override { return caps_; }
    const char* device() const override { return name_.c_str(); }
    bool sharesAddresses() const override { return !foreign_; }
    // work was given to the GPU and it never said it was done: its memory is nobody else's until this process ends
    bool stuck() const { return stuck_; }
    void* allocate(uint64_t bytes, uint32_t* memory) override;
    void release(uint32_t memory) override;
    bool play(const std::vector<const Stream*>& streams, std::string* why) override;

private:
    // --- things ---
    static constexpr uint32_t kOwn = 0x80000000u;   // from here on they are the driver's own, which no stream names
    struct Part {                              // of an image: a layer of a level
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkPipelineStageFlags wrote = 0, read = 0;   // since when somebody else last wrote it
        VkAccessFlags how = 0;                      // of WROTE
        VkPipelineStageFlags seenBy = 0;            // who has been shown what WROTE wrote
        uint32_t batch = 0;                         // the barrier it last waits in
    };
    struct Image {
        ImageRecord is{};
        Format format;
        VkImage image = VK_NULL_HANDLE;
        Heap::Room room;
        uint32_t heap = 0;
        std::vector<Part> parts;               // level * layers + layer
        std::vector<uint32_t> views;
    };
    struct View {
        ViewRecord is{};
        Format format;
        VkImageView view = VK_NULL_HANDLE;
        VkImageAspectFlags aspect = 0;
    };
    struct SetLayout {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        uint32_t bindings = 0;
        uint8_t kinds[128] = {};               // by binding: a Bound and 1, or 0
    };
    struct Shader {
        VkShaderModule module = VK_NULL_HANDLE;
        ShaderStage stage{};
        ShaderUses uses{};
        SetLayout sets[2];                     // of what it uses: its buffers, and the rest
    };
    struct Pipeline {
        bool kernel = false;
        PipelineState state;
        KernelRecord compute{};
        VkPipelineLayout layout = VK_NULL_HANDLE;
        SetLayout sets[4];
        VkPipeline whole = VK_NULL_HANDLE;                            // a kernel's
        std::vector<std::pair<uint32_t, VkPipeline>> forTargets;      // a draw's: by the number of the kind of pass
    };
    struct Memory {
        Heap::Room room;
        bool own = false;
        // of what was given: a buffer over this much of it and no more, for a vertex past its end is read all the same
        VkBuffer alone = VK_NULL_HANDLE;
        uint8_t* at = nullptr;
        uint64_t bytes = 0;
    };
    struct Range {
        VkBuffer buffer = VK_NULL_HANDLE;
        uint64_t offset = 0;
        uint8_t* at = nullptr;
    };
    // what a pass has in common with others that the same pipelines serve
    struct TargetKind {
        VkFormat color[8] = {}, depth = VK_FORMAT_UNDEFINED;
        uint32_t samples = 1, inputs = 0, alpha = 0;
        bool operator==(const TargetKind& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    struct PassKind {
        TargetKind targets;
        uint32_t resolves = 0;
        uint8_t load[10] = {}, store[10] = {};      // colours, depth, stencil
        uint32_t general = 0;                       // a bit for each colour in VK_IMAGE_LAYOUT_GENERAL, and 256: the depth
        uint8_t unused[4] = {};
        bool operator==(const PassKind& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    struct Frame {
        VkRenderPass pass;
        uint32_t views[17], width, height;
        VkFramebuffer frame;
    };

    // --- driver.cpp ---
    bool addPiece(Heap* heap, uint64_t bytes, uint32_t types, bool buffers, std::string* why);
    bool room(uint64_t bytes, Heap::Room* out);              // of memory both sides see
    bool takeGiven(PFN_vkGetInstanceProcAddr get, std::string* why);
    VkResult bufferOver(uint64_t bytes, bool given, VkBuffer* out);
    // of the types in TYPES the one that is best for memory both sides see, or for what is the GPU's alone; ~0: none
    uint32_t typeOf(uint32_t types, bool shared) const;
    bool addImage(const ImageRecord& r);
    void dropImage(Image& i);
    bool addView(const ViewRecord& r);
    bool does(const Format& f, uint32_t usage, VkFormatFeatureFlags* no = nullptr);
    bool sound(const PipelineState& s) const;
    bool addSampler(const SamplerRecord& r);
    bool addShader(const ShaderRecord& r, const uint32_t* words);
    bool addPipeline(const PipelineRecord& r);
    bool addKernel(const KernelRecord& r);
    bool layoutOf(const Shader* first, const Shader* second, Pipeline* p);
    VkPipeline pipelineFor(Pipeline& p, const TargetKind& kind, VkRenderPass pass);
    VkRenderPass passFor(const PassKind& kind);
    VkFramebuffer frameFor(VkRenderPass pass, const uint32_t (&views)[17], uint32_t count, uint32_t w, uint32_t h);
    bool failed(const std::string& what) {
        if (why_.empty()) why_ = what;
        return false;
    }
    bool failed(const char* what, VkResult r) { return r == VK_SUCCESS || failed(std::string(what) + ": " + nameOf(r)); }

    // --- play.cpp ---
    struct Reader;
    struct Draws {
        const PassRecord& is;
        TargetKind kind;
        VkRenderPass pass;
    };
    bool playOne(Reader* r);
    bool playRows(const RowsRecord& r, bool up);
    bool playPass(Reader* r);
    bool playDraw(const Reader& r, const Draws& d);
    bool playDispatch(const Reader& r);
    bool playCopy(const CopyRecord& r);
    bool playFill(const FillRecord& r);
    bool playBlit(const BlitRecord& r);
    bool playApart(const BlitRecord& r);
    bool playTurn(const BlitRecord& r);
    // where P is, with BYTES after it
    bool range(const Place& p, uint64_t bytes, Range* out);
    template <typename T>
    T* find(std::unordered_map<uint32_t, T>& in, uint32_t id, const char* what) {
        const auto it = in.find(id);
        if (it != in.end()) return &it->second;
        failed(std::string(what) + " numbered " + std::to_string(id) + ", which is not there");
        return nullptr;
    }
    // Parts of an image, or the buffers, about to be used so: what they have to wait for goes into the next barrier()
    void use(Image& i, uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers, VkImageLayout layout, VkPipelineStageFlags stages, VkAccessFlags access);
    void useBuffers(VkPipelineStageFlags stages, VkAccessFlags access);
    void barrier();
    // what the draws of a pass, or a dispatch, are given
    enum InPass : uint32_t { kSampledThere = 1, kStoredThere = 2, kDrawnThere = 4, kFetchedThere = 8 };
    bool look(const BoundRecord* bounds, uint32_t count);
    bool useImages(const BoundRecord* bounds, uint32_t count, bool kernel, bool stored);
    uint32_t viewOf(const BoundRecord& b);
    VkImageLayout layoutOf(uint32_t image, bool stored);
    bool bindSets(const Pipeline& p, const BoundRecord* bounds, uint32_t count);
    bool newSet(VkDescriptorSetLayout layout, VkDescriptorSet* out);
    bool scratch(uint64_t bytes, Range* out);
    bool queriesFor(uint32_t more);
    bool finish();
    void cleanUp();

    bool stuck_ = false;
    const bool foreign_;         // the streams come from another process: its addresses are none here
    const Given given_;
    VkDeviceMemory givenMemory_ = VK_NULL_HANDLE;
    uint32_t givenType_ = 0;
    Functions f_;
    void* library_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkPhysicalDeviceLimits limits_{};
    VkPhysicalDeviceMemoryProperties memories_{};
    uint32_t family_ = 0;
    uint32_t lanesAsked_ = 0;   // of a kernel's SIMD-groups, where a pipeline may ask
    bool namesFormats_ = false, mirrorsOnce_ = false, preciseCounts_ = false;
    std::string name_;
    Caps caps_;

    std::mutex lock_;
    std::string why_;            // what went wrong first in this stream
    Heap shared_;                // memory both sides see
    Heap images_[VK_MAX_MEMORY_TYPES];
    std::unordered_map<uint32_t, Memory> memory_;
    std::unordered_map<uint32_t, Image> imageOf_;
    std::unordered_map<uint32_t, View> viewOf_;
    std::unordered_map<uint32_t, VkSampler> samplerOf_;
    std::unordered_map<uint32_t, Shader> shaderOf_;
    std::unordered_map<uint32_t, Pipeline> pipelineOf_;
    std::vector<TargetKind> kinds_;
    std::vector<std::pair<PassKind, VkRenderPass>> passes_;
    std::vector<Frame> frames_;
    std::vector<std::pair<uint64_t, uint32_t>> nothings_;   // by shape: the view
    uint32_t nextOwn_ = kOwn, nextMemory_ = 1;
    uint32_t slots_ = 0;                                    // the vertex buffers bound so far
    uint32_t zeros_ = 0;                                    // memory of zeros, for a buffer that is none
    // What this device has compiled goes to the others (given_.compiled) once it has compiled nothing for a while, for asking
    // the driver for it takes time, and a program compiles all it needs in its first second
    void shareCompiled(bool atOnce);
    VkPipelineCache cache_ = VK_NULL_HANDLE;
    uint32_t unshared_ = 0;                 // pipelines made since
    std::chrono::steady_clock::time_point madeLast_{};

    // of the stream being played
    VkCommandPool commands_ = VK_NULL_HANDLE;
    VkCommandBuffer cb_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    std::vector<VkImageMemoryBarrier> imageBarriers_;
    VkMemoryBarrier memoryBarrier_{};
    VkPipelineStageFlags from_ = 0, to_ = 0;
    struct {
        VkPipelineStageFlags wrote = 0, read = 0, seenBy = 0;
        VkAccessFlags how = 0, seenAs = 0;
    } buffers_;
    uint32_t batch_ = 1;
    std::unordered_map<uint32_t, uint32_t> inPass_;         // the images of a pass, and what they are in it
    std::vector<VkDescriptorPool> pools_;
    size_t pool_ = 0;
    struct {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        std::vector<BoundRecord> bounds;
    } bound_[4];
    std::vector<BoundRecord> scratchBounds_;                // reused across bindSets() calls to avoid per-draw heap churn
    bool computes_ = false;                                 // whose sets those are
    VkPipeline pipelineNow_ = VK_NULL_HANDLE;
    std::vector<VkQueryPool> queries_;
    struct Count {
        uint64_t* at;
        bool resets;
    };
    std::vector<Count> counts_;
    struct Row {
        const uint8_t* from;
        uint8_t* to;
        uint64_t bytes, fromPitch, toPitch;
        uint32_t rows;
    };
    std::vector<Row> after_;                                // rows to copy when the GPU is done
    std::vector<Heap::Room> scratch_;
    std::vector<Image> goneImages_;
    std::vector<VkImageView> goneViews_;
    std::vector<VkFramebuffer> goneFrames_;
};

// openDriver() for the streams of another process, over memory both can see; GET as there
std::unique_ptr<Driver> openDriver(void* get, const Given& given, std::string* why);

}  // namespace arcturus::engine::vulkan

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
// arcturus_engine.h over the C++ core.
#include <string>

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <pthread.h>
#endif

#include <dirent.h>
#include <stdlib.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

#include "core/command.hpp"
#include "compiler/compiler.hpp"
#include "core/job_transport.hpp"
#include "cpu/cpu.hpp"
#include "core/target.hpp"
#include "adreno/fake_gpu.hpp"
#include "arcturus-engine/arcturus_engine.h"
#include "adreno/a6xx.hpp"
#include "core/metallib.hpp"
#include "tests/fixtures/copy_depth_fs_bc.hpp"
#include "tests/fixtures/copy_stencil_fs_bc.hpp"
#include "tests/fixtures/depth16_rows_bc.hpp"
#include "tests/fixtures/depth_rows_bc.hpp"
#include "tests/fixtures/null_fs_bc.hpp"
#include "tests/fixtures/resolve_depth_fs_bc.hpp"
#include "tests/fixtures/resolve_stencil_fs_bc.hpp"
#include "tests/fixtures/rows_depth16_fs_bc.hpp"
#include "tests/fixtures/rows_depth_fs_bc.hpp"
#include "tests/fixtures/rows_stencil_fs_bc.hpp"
#include "tests/fixtures/stencil_rows_bc.hpp"
#include "tests/fixtures/window_vs_bc.hpp"
#include "core/command_render.hpp"
#include "core/texture.hpp"
#include "vulkan/device.hpp"
#include "vulkan/wire.hpp"

using namespace arcturus::engine;

namespace {
thread_local std::string lastError;

const char* failed(const std::string& why) {
    lastError = why;
    return nullptr;
}
}  // namespace

namespace {
// Deferred recording (arcturus_engine_queue_set_deferred): what a command buffer is told to record is done by one thread
// of the queue's own, in the order it was told, while the caller goes on -- CoreAnimation's render thread then spends
// on a draw only the copy of its arguments, and the encoding (some 40 us a draw on the phone, 2 November) runs on
// another core beside its next work. One thread for all of a queue's command buffers: CommandQueue's pools are not made
// for two recorders at once, and commits stay in order. What the caller asks back waits for that buffer's work first.
class Deferrer {
public:
    Deferrer() : thread_([this] { run(); }) {}
    ~Deferrer() {
        {
            std::lock_guard<std::mutex> g(m_);
            quit_ = true;
        }
        more_.notify_all();
        thread_.join();
    }
    void post(std::shared_ptr<std::atomic<int>> pending, std::function<void()> f) {
        reapRetired();
        pending->fetch_add(1);
        bool wake;
        {
            std::lock_guard<std::mutex> g(m_);
            q_.push_back(Job{std::move(pending), std::move(f)});
            wake = asleep_;
            asleep_ = false;
        }
        // (a wake is a system call: none for the draws that come while the thread is at work, which are nearly all)
        if (wake) more_.notify_one();
    }
    // until the jobs posted for one command buffer are done
    void drain(std::atomic<int>* pending) {
        if (pending->load() == 0 || mine()) return;
        reapRetired();
        std::unique_lock<std::mutex> g(m_);
        waiting_++;
        done_.wait(g, [&] { return pending->load() == 0; });
        waiting_--;
    }
    // until every job is done (before the caller records something itself)
    void drainAll() {
        if (mine()) return;
        reapRetired();
        std::unique_lock<std::mutex> g(m_);
        waiting_++;
        done_.wait(g, [&] { return q_.empty() && !busy_; });
        waiting_--;
    }
    // whether this is its own thread: what is done there is done at once. (Another queue's thread is a caller like any)
    bool mine() const { return worker_ == this; }
    // hand a Deferrer reference that would otherwise be dropped on its own worker thread to a graveyard, let go later
    // from a non-worker thread (reapRetired); joining a thread to itself would terminate the process
    static void retire(std::shared_ptr<Deferrer> d) {
        std::lock_guard<std::mutex> g(retireLock());
        retired().push_back(std::move(d));
    }
private:
    static std::mutex& retireLock() { static std::mutex m; return m; }
    static std::vector<std::shared_ptr<Deferrer>>& retired() { static std::vector<std::shared_ptr<Deferrer>> v; return v; }
    static void reapRetired() {
        if (worker_ != nullptr) return;   // (among them may be the one whose thread this is)
        std::vector<std::shared_ptr<Deferrer>> dead;
        { std::lock_guard<std::mutex> g(retireLock()); dead.swap(retired()); }
        // (cleared here, off any worker thread: each Deferrer's own thread is joined by this one, never by itself)
    }
    struct Job { std::shared_ptr<std::atomic<int>> pending; std::function<void()> f; };
    void run() {
#ifdef __APPLE__
        // Match the compositor's UI QoS so deferred recording and GPU submission stay on performance cores during animation.
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        worker_ = this;
        std::unique_lock<std::mutex> g(m_);
        std::deque<Job> taken;
        for (;;) {
            while (!quit_ && q_.empty()) {
                asleep_ = true;
                more_.wait(g);
            }
            asleep_ = false;
            if (q_.empty()) return;
            // (all there are at once: the lock is taken once for them, not twice for each)
            taken.swap(q_);
            busy_ = true;
            g.unlock();
            while (!taken.empty()) {
                Job j = std::move(taken.front());
                taken.pop_front();
                j.f();
                j.f = nullptr;   // (what it holds is let go before anybody is told that it is done)
                if (j.pending->fetch_sub(1) == 1) {
                    // (a command buffer's last: whoever waits for that one goes on, the others' jobs still to come)
                    std::lock_guard<std::mutex> l(m_);
                    if (waiting_ != 0) done_.notify_all();
                }
            }
            g.lock();
            busy_ = false;
            if (waiting_ != 0) done_.notify_all();
        }
    }
    std::mutex m_;
    std::condition_variable more_, done_;
    std::deque<Job> q_;
    bool busy_ = false, quit_ = false, asleep_ = false;
    int waiting_ = 0;   // how many wait for done_
    static thread_local const Deferrer* worker_;   // whose thread this is, if any's
    std::thread thread_;   // last: started once the members above exist
};
thread_local const Deferrer* Deferrer::worker_ = nullptr;
}  // namespace

struct arcturus_engine_device {
    std::unique_ptr<Gpu> gpu;
};
struct arcturus_engine_buffer {
    std::shared_ptr<Buffer> buffer;
};
struct arcturus_engine_library {
    std::vector<uint8_t> bytes;   // the library's own copy: MetalLibrary points into it
    MetalLibrary lib;
};
struct arcturus_engine_kernel {
    std::shared_ptr<CompiledKernel> kernel;   // shared with every command buffer that dispatched it and has not completed
    // the same function for grids whose last groups are partial, compiled at the first of them (unevenOf), and what it
    // is compiled from
    std::mutex mu;
    std::shared_ptr<CompiledKernel> uneven;
    std::vector<uint8_t> bitcode;
    FunctionConstants constants;
    std::optional<KernelStageInput> stageIn;
};
struct arcturus_engine_queue {
    std::shared_ptr<CommandQueue> queue;   // (its command buffers hold it too: freed with the last of them)
    std::shared_ptr<Deferrer> deferrer;   // arcturus_engine_queue_set_deferred's; destroyed first (its thread drains)
    ~arcturus_engine_queue() { deferrer.reset(); }
};
namespace { class Named; }
struct arcturus_engine_cb {
    arcturus_engine_cb();
    ~arcturus_engine_cb();
    std::shared_ptr<CommandBuffer> cb;
    std::unique_ptr<Named> named;   // deferred recording: what the draws posted name
    // arcturus_engine_cb_set_vertex_textures's tables, sticky as an encoder's state is: the texture objects held so that
    // what a later draw names is alive, the samplers copied (their four words are all a draw takes)
    std::vector<std::shared_ptr<Texture>> vsTextures;
    std::vector<std::optional<Sampler>> vsSamplers;
    uint32_t threadgroupLength = 0;   // arcturus_engine_cb_set_threadgroup_length's, for the dispatches that follow
    uint32_t threadgroupLengths[8] = {};   // by [[threadgroup(n)]]: arcturus_engine_cb_set_threadgroup_length_at's (0 is the above)
    std::shared_ptr<Buffer> indirect;  // arcturus_engine_cb_set_indirect's, for the next draw alone
    std::vector<CommandBuffer::DrawTime> drawTimes;   // arcturus_engine_cb_draw_time's, read at its first call (I 0)
    uint64_t indirectOffset = 0;
    std::shared_ptr<Deferrer> deferrer;   // the queue's, when it records deferred
    // jobs posted for this buffer and not yet done; shared so a job counting itself done keeps the counter alive even
    // if the command buffer was freed inside that job (a completion handler releasing the last reference)
    std::shared_ptr<std::atomic<int>> pending = std::make_shared<std::atomic<int>>(0);
};
struct arcturus_engine_texture {
    std::shared_ptr<Texture> texture;   // its Buffer is kept by every command buffer that dispatched over it
};
struct arcturus_engine_sampler {
    Sampler sampler;                    // four words, copied into each dispatch's table: nothing of it stays on the GPU
};
struct arcturus_engine_program {
    std::shared_ptr<CompiledProgram> program;   // shared with every command buffer that drew with it and has not completed
    unsigned color = 0;                         // the colour format it was linked for (arcturus_engine_program_specialize links again)
};

namespace {
// deferred recording: whether this call is to be posted rather than done here, and copies of what it names that outlive
// the caller's (the handles are a shared_ptr each: a copy keeps the object alive whatever the caller frees meanwhile)
bool deferring(arcturus_engine_cb* cb) { return cb->deferrer != nullptr && !cb->deferrer->mine(); }
void syncAll(arcturus_engine_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drainAll(); }
void syncOne(arcturus_engine_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drain(cb->pending.get()); }
template <class H>
struct Handles {
    std::vector<H> copies;
    std::vector<H*> ptrs;
    bool given = false;
    void take(H* const* a, unsigned n) {
        given = a != nullptr;
        copies.resize(n);
        ptrs.assign(n, nullptr);
        for (unsigned i = 0; a != nullptr && i < n; i++) {
            if (a[i] != nullptr) {
                copies[i] = *a[i];
                ptrs[i] = &copies[i];
            }
        }
    }
    H* const* get() const { return given ? ptrs.data() : nullptr; }
};
// a render pass and the textures and buffer it names (made in place: it points into itself)
struct PassCopy {
    arcturus_engine_render_pass pass;
    arcturus_engine_texture color0, depth, stencil, more[7], resolve[8];
    arcturus_engine_buffer visibility;
    bool given = false;
    void take(const arcturus_engine_render_pass* p) {
        if (p == nullptr) return;
        given = true;
        pass = *p;
        if (p->color0 != nullptr) { color0 = *p->color0; pass.color0 = &color0; }
        if (p->depth != nullptr) { depth = *p->depth; pass.depth = &depth; }
        if (p->stencil != nullptr) { stencil = *p->stencil; pass.stencil = &stencil; }
        for (int i = 0; i < 7; i++) {
            if (p->more[i].texture != nullptr) { more[i] = *p->more[i].texture; pass.more[i].texture = &more[i]; }
        }
        if (p->visibility != nullptr) { visibility = *p->visibility; pass.visibility = &visibility; }
        for (int i = 0; i < 8; i++) {
            if (p->resolve[i] != nullptr) { resolve[i] = *p->resolve[i]; pass.resolve[i] = &resolve[i]; }
        }
    }
    const arcturus_engine_render_pass* get() const { return given ? &pass : nullptr; }
    // whether the objects behind P's handles are those copied (its words being the same)
    bool names(const arcturus_engine_render_pass& p) const {
        auto same = [](const arcturus_engine_texture* t, const arcturus_engine_texture& c) { return t == nullptr || t->texture == c.texture; };
        bool all = same(p.color0, color0) && same(p.depth, depth) && same(p.stencil, stencil) &&
                   (p.visibility == nullptr || p.visibility->buffer == visibility.buffer);
        for (int i = 0; i < 7; i++) all = all && same(p.more[i].texture, more[i]);
        for (int i = 0; i < 8; i++) all = all && same(p.resolve[i], resolve[i]);
        return all;
    }
};
/*
 * What a deferred command buffer's posted draws name, kept by the buffer and not by each draw. A draw had copies of its
 * own, on the heap: ten allocations and more, each on the caller's thread and freed on the recording one, and a count
 * of references for every buffer and texture, whose cache line went from one thread's core to the other's and back.
 * That was a tenth of the window server's render thread while Control Center opened (POCO X5 Pro, 2026-12-25). Here an
 * object named again is the copy made the first time, a pass's draws share its copy, and a draw's own words come out
 * of a slab. Written by the caller's thread alone; read by the recording one, which is told of a draw after it is all
 * here (Deferrer's lock). Let go when the buffer has completed, or is freed.
 */
class Named {
public:
    Named() = default;
    Named(const Named&) = delete;
    Named& operator=(const Named&) = delete;
    ~Named() {
        Spare& s = spare();
        std::lock_guard<std::mutex> g(s.lock);
        while (!slabs_.empty() && s.slabs.size() < kSpareSlabs) {
            s.slabs.push_back(std::move(slabs_.back()));
            slabs_.pop_back();
        }
    }
    arcturus_engine_buffer* buffer(const arcturus_engine_buffer* b) { return b != nullptr ? named(buffers_, lastBuffers_, *b, b->buffer.get(), [](const auto& h) { return h.buffer.get(); }) : nullptr; }
    arcturus_engine_texture* texture(const arcturus_engine_texture* t) { return t != nullptr ? named(textures_, lastTextures_, *t, t->texture.get(), [](const auto& h) { return h.texture.get(); }) : nullptr; }
    arcturus_engine_program* program(const arcturus_engine_program* p) {
        if (programs_.empty() || programs_.back().program != p->program || programs_.back().color != p->color) programs_.push_back(*p);
        return &programs_.back();
    }
    const arcturus_engine_render_pass* pass(const arcturus_engine_render_pass* p) {
        if (p == nullptr) return nullptr;
        // (the same words, and the same objects still behind them: an object's handle may have been freed and its address
        // given to another's meanwhile; the copy keeps the object itself, so that its address is no other's)
        if (passes_.empty() || std::memcmp(&given_, p, sizeof given_) != 0 || !passes_.back().names(*p)) {
            passes_.emplace_back();
            passes_.back().take(p);
            std::memcpy(&given_, p, sizeof given_);
        }
        return passes_.back().get();
    }
    template <class T>
    T* words(size_t n) {
        static_assert(std::is_trivially_destructible_v<T> && alignof(T) <= 16);
        const size_t bytes = (n * sizeof(T) + 15) & ~size_t(15);
        if (bytes > kSlab) return reinterpret_cast<T*>(large_.emplace_back(new Block[bytes / sizeof(Block)]).get());
        if (slabs_.empty() || at_ + bytes > kSlab) {
            slabs_.push_back(slab());
            at_ = 0;
        }
        T* w = reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(slabs_.back().get()) + at_);
        at_ += bytes;
        return w;
    }
    template <class T>
    const T* copy(const T* a, unsigned n) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (a == nullptr) return nullptr;
        T* w = words<T>(n);
        if (n != 0) std::memcpy(w, a, n * sizeof(T));
        return w;
    }
private:
    struct alignas(16) Block { uint8_t bytes[16]; };
    static constexpr size_t kSlab = 64 << 10, kSpareSlabs = 16, kLast = 32;
    struct Spare {
        std::mutex lock;
        std::vector<std::unique_ptr<Block[]>> slabs;
    };
    static Spare& spare() {
        static Spare* s = new Spare;   // (never destroyed: a buffer may be destroyed as the process exits)
        return *s;
    }
    static std::unique_ptr<Block[]> slab() {
        {
            Spare& s = spare();
            std::lock_guard<std::mutex> g(s.lock);
            if (!s.slabs.empty()) {
                std::unique_ptr<Block[]> b = std::move(s.slabs.back());
                s.slabs.pop_back();
                return b;
            }
        }
        return std::unique_ptr<Block[]>(new Block[kSlab / sizeof(Block)]);
    }
    template <class H, class Object, class Of>
    static H* named(std::deque<H>& all, H* (&last)[kLast], const H& given, const Object* object, Of of) {
        H*& l = last[(reinterpret_cast<uintptr_t>(object) >> 4) * 2654435761u >> 7 & (kLast - 1)];
        if (l == nullptr || of(*l) != object) l = &all.emplace_back(given);
        return l;
    }
    std::deque<arcturus_engine_buffer> buffers_;   // (deques: what is in them stays where it is)
    std::deque<arcturus_engine_texture> textures_;
    std::deque<arcturus_engine_program> programs_;
    std::deque<PassCopy> passes_;
    arcturus_engine_buffer* lastBuffers_[kLast] = {};
    arcturus_engine_texture* lastTextures_[kLast] = {};
    arcturus_engine_render_pass given_{};            // the last pass as it was given
    std::vector<std::unique_ptr<Block[]>> slabs_, large_;
    size_t at_ = 0;
};
// a draw done on the queue's thread is refused there: what the caller would have done with a refusal, done there
void refusedThere(arcturus_engine_cb* cb, int r) {
    if (r == 0) return;
    std::fprintf(stderr, "ArcturusEngine: refused (deferred): %s\n", lastError.c_str());
    cb->cb->refuseWork(lastError);
}
}  // namespace

arcturus_engine_cb::arcturus_engine_cb() = default;
arcturus_engine_cb::~arcturus_engine_cb() = default;

namespace arcturus::engine { extern std::atomic<uint32_t> gBuffersMade, gBuffersReused; extern std::atomic<uint64_t> gBytesMade; }
extern "C" {
void arcturus_engine_buffer_counts(unsigned* made, unsigned* reused, unsigned long long* bytes) {
    *made = arcturus::engine::gBuffersMade.exchange(0);
    *reused = arcturus::engine::gBuffersReused.exchange(0);
    *bytes = arcturus::engine::gBytesMade.exchange(0);
}


const char* arcturus_engine_error(void) { return lastError.c_str(); }

void arcturus_engine_draw_stats(uint64_t out[8]) {
    namespace d = arcturus::engine::drawstats;
    std::atomic<uint64_t>* c[8] = {&d::draws, &d::wordsIn, &d::regPackets, &d::regPacketsKept, &d::groupsSame, &d::groupsBuilt, &d::wordsToGpu, &d::joined};
    for (int i = 0; i < 8; i++) out[i] = c[i]->exchange(0, std::memory_order_relaxed);
}

void arcturus_engine_draw_group_stats(uint64_t built[8], uint64_t words[8], uint64_t own[8]) {
    namespace d = arcturus::engine::drawstats;
    for (int g = 0; g < 8; g++) {
        built[g] = d::builtBy[g].exchange(0, std::memory_order_relaxed);
        words[g] = d::wordsBy[g].exchange(0, std::memory_order_relaxed);
        own[g] = d::ownWordsBy[g].exchange(0, std::memory_order_relaxed);
    }
}

// Tiles, GMEM offsets and the shader compiler are built for one chip (a6xx.hpp). A kernel that does not say (0) is taken at its
// word that it is that one: only a chip it names as another is refused, so that the window server stays on OpenGL ES there.
bool arcturus_engine_chip_known(uint32_t chip) { return chip == 0 || adrenoServed(chip); }
[[maybe_unused]] static bool chipKnown(uint32_t chip) { return arcturus_engine_chip_known(chip); }

// (a kernel is compiled for the process's device, and is not told which that is)
static std::atomic<uint32_t> gLanes{0}, gThreads{0};
static arcturus_engine_device* deviceOn(std::unique_ptr<Transport> t) {
    auto* d = new arcturus_engine_device;
    gLanes = t->lanes(), gThreads = t->threads();
    d->gpu = std::make_unique<Gpu>(std::move(t));
    return d;
}

#ifdef __APPLE__
#if TARGET_OS_IPHONE || defined(ARCTURUS_ENGINE_IOKIT)
// The boot screen's bar (the kernel's darwin_boot_progress, DarwinGPU's request 0x7a): the window server's stages, found
// in the cache or compiled, of as many as its cache holds -- what the last boots asked for -- or of 200 when it is empty
// (the first start: CoreAnimation's warm-up is 200 and more). The kernel draws it only while the boot logo is up.
namespace {
constexpr uint32_t kBootProgress = 0x7a;
std::mutex gBootLock;                 // stages are compiled on several threads, and the device may be closed meanwhile
Transport* gBootTransport;
std::atomic<uint32_t> gBootDone;
uint32_t gBootExpected = 200;

uint32_t stagesCached() {
    const char* dir = getenv("ARCTURUS_ENGINE_CACHE");
    DIR* d = dir != nullptr ? opendir(dir) : nullptr;
    if (d == nullptr) return 0;
    uint32_t n = 0;
    while (struct dirent* e = readdir(d)) {
        const size_t len = strlen(e->d_name);
        n += len > 6 && strcmp(e->d_name + len - 6, ".stage") == 0;
    }
    closedir(d);
    return n;
}

void bootTick() {
    const uint32_t done = ++gBootDone;
    std::lock_guard<std::mutex> g(gBootLock);
    Transport* t = gBootTransport;
    if (t == nullptr) return;
    if (done > 2 * gBootExpected) {
        gBootTransport = nullptr;       // (long past the first frame: the kernel no longer draws it)
        return;
    }
    struct {
        uint32_t done, expected;
    } progress = {done, gBootExpected};
    if (t->call(kBootProgress, &progress, sizeof(progress)) == ENOSYS) gBootTransport = nullptr;   // (an older kernel)
}

void bootProgressFrom(Transport& t) {
    const char* name = getprogname();
    if (name == nullptr || strcmp(name, "backboardd") != 0) return;
    std::lock_guard<std::mutex> g(gBootLock);
    if (gBootTransport != nullptr) return;
    const uint32_t cached = stagesCached();
    gBootExpected = cached == 0 ? 200 : cached < 40 ? 40 : cached > 400 ? 400 : cached;
    gBootTransport = &t;
    stageLookedUp = bootTick;
}
void bootProgressEnds(const Transport& t) {
    std::lock_guard<std::mutex> g(gBootLock);
    if (gBootTransport == &t) gBootTransport = nullptr;
}
}  // namespace
#endif
#endif

// The processor asked for by name (ARCTURUS_ENGINE_PROCESSOR=1), to see the two side by side. Who wants it only where there is
// no GPU for this engine opens it after arcturus_engine_open() has refused (metal/plugin/device.m, hm_open_device()).
static bool processorAskedFor() {
    const char* e = getenv("ARCTURUS_ENGINE_PROCESSOR");
    return e != nullptr && e[0] != 0 && strcmp(e, "0") != 0;
}

arcturus_engine_device* arcturus_engine_open(void) {
    if (processorAskedFor()) return arcturus_engine_open_processor();
#ifdef __APPLE__
#if TARGET_OS_IPHONE || defined(ARCTURUS_ENGINE_IOKIT)
    std::string why;
    std::unique_ptr<Transport> t = openKernelGpu(&why);
#ifdef ARCTURUS_ENGINE_RUST
    // no GPU this engine has packets for: the phone's own Vulkan driver, where the kernel says there is one (gsi/gpud)
    std::string wireWhy;
    if (std::unique_ptr<vulkan::Wire> wire = t == nullptr ? vulkan::openWire(&wireWhy) : nullptr) {
        if (auto link = vulkan::openRemote(std::move(wire), &why)) return openOver(vulkan::openDevice(std::move(link)));
    }
#endif
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    arcturus_engine_device* d = deviceOn(std::move(t));
    if (!chipKnown(d->gpu->chipId())) {
        char text[256];
        snprintf(text, sizeof(text), "the GPU's chip ID is %#x: the tables of this driver are the Adreno's of chip ID %#x (a6xx.hpp), another's would hang it "
                 "(ARCTURUS_ENGINE_PROCESSOR=1 draws with the processor instead)",
                 d->gpu->chipId(), a6xx::kChipId);
        failed(text);
        delete d;
        return nullptr;
    }
    setTarget(Target{Executor::kAdreno, a6xx::kChipId});
    bootProgressFrom(d->gpu->transport());
    d->gpu->setPoolEnabled(true);
    return d;
#endif
#endif
    failed("no kernel GPU on this system (the driver talks to darwin's DarwinGPU, on the phone)");
    return nullptr;
}

arcturus_engine_device* arcturus_engine_open_fake(void) {
    setTarget(Target{Executor::kAdreno, a6xx::kChipId});
    auto fake = std::make_unique<FakeGpu>(true);
    fake->addSurface(ARCTURUS_ENGINE_FAKE_SURFACE, 16, 16, 64, 0x42475241);   // 'BGRA', as the display's
    fake->surfaceShown(ARCTURUS_ENGINE_FAKE_SURFACE);
    return deviceOn(std::move(fake));
}

extern "C++" arcturus_engine_device* arcturus::engine::openOver(std::unique_ptr<Transport> t) {
    setTarget(Target{Executor::kProcessor, 0});
    arcturus_engine_device* d = deviceOn(std::move(t));
    d->gpu->setPoolEnabled(true);
    return d;
}
arcturus_engine_device* arcturus_engine_open_processor(void) { return openOver(cpu::openProcessor()); }
unsigned arcturus_engine_processor_threads(const char* bootargs) {
    static const char key[] = "metal_threads=";
    unsigned n = 0;
    for (const char* at = bootargs; at != nullptr && (at = strstr(at, key)) != nullptr; at += sizeof key - 1) {
        if (at != bootargs && at[-1] != ' ') continue;
        const char* v = at + sizeof key - 1;
        char* end = nullptr;
        const unsigned long asked = *v >= '1' && *v <= '9' ? strtoul(v, &end, 10) : 0;
        if (asked >= 1 && asked <= 16 && (*end == 0 || *end == ' ')) {
            n = unsigned(asked);
            break;
        }
    }
    cpu::setMostThreads(n);
    return n;
}
int arcturus_engine_processor_choice(const char* bootargs) {
    static const char key[] = "metal_cpu=";
    for (const char* at = bootargs; at != nullptr && (at = strstr(at, key)) != nullptr; at += sizeof key - 1) {
        if (at != bootargs && at[-1] != ' ') continue;      // (the end of another argument's name)
        const char v = at[sizeof key - 1], end = v != 0 ? at[sizeof key] : 0;
        if ((v == '0' || v == '1') && (end == 0 || end == ' ')) return v - '0';
    }
    return -1;
}
bool arcturus_engine_processor_start_allowed(const char* dir, const char* name, const char* boot, uint64_t now) { return cpu::startAllowed(dir, name, boot, now); }
void arcturus_engine_processor_programs(char* text, size_t size) {
    cpu::load::byProgram = true;
    snprintf(text, size, "%s", cpu::load::programs(14).c_str());
}
unsigned arcturus_engine_processor_load(unsigned* jobs, unsigned long long* us) {
    *jobs = cpu::load::jobs.exchange(0, std::memory_order_relaxed);
    *us = cpu::load::us.exchange(0, std::memory_order_relaxed);
    return cpu::threadsNow();
}
bool arcturus_engine_on_processor(arcturus_engine_device* d) { return d->gpu->takesJobs() && arcturus_engine_driver_name(d) == nullptr; }
const char* arcturus_engine_driver_name(arcturus_engine_device* d) { return d->gpu->transport().driverName(); }

void arcturus_engine_close(arcturus_engine_device* d) {
#if defined(__APPLE__) && (TARGET_OS_IPHONE || defined(ARCTURUS_ENGINE_IOKIT))
    if (d != nullptr) bootProgressEnds(d->gpu->transport());
#endif
    delete d;
}

uint64_t arcturus_engine_gpu_id(arcturus_engine_device* d) { return d->gpu->chipId(); }

int arcturus_engine_has_compiler(void) { return hasCompiler() ? 1 : 0; }

arcturus_engine_library* arcturus_engine_library_open(const void* data, size_t size) {
    auto* l = new arcturus_engine_library;
    l->bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    if (!l->lib.parse(l->bytes.data(), l->bytes.size())) {
        failed(l->lib.why());
        delete l;
        return nullptr;
    }
    return l;
}

void arcturus_engine_library_free(arcturus_engine_library* l) { delete l; }
unsigned arcturus_engine_library_count(arcturus_engine_library* l) { return unsigned(l->lib.functions().size()); }

const char* arcturus_engine_library_name(arcturus_engine_library* l, unsigned i) {
    return i < l->lib.functions().size() ? l->lib.functions()[i].name.c_str() : nullptr;
}

int arcturus_engine_library_type(arcturus_engine_library* l, unsigned i) {
    return i < l->lib.functions().size() ? int(l->lib.functions()[i].type) : -1;
}

static FunctionConstants constantsOf(const arcturus_engine_constant* c, unsigned count) {
    FunctionConstants out;
    for (unsigned i = 0; c != nullptr && i < count; i++) out.push_back(FunctionConstant{c[i].index, c[i].bits, {c[i].more[0], c[i].more[1], c[i].more[2]}});
    return out;
}

arcturus_engine_kernel* arcturus_engine_kernel_compile_bitcode(const void* bitcode, size_t size) {
    return arcturus_engine_kernel_compile_bitcode_constants(bitcode, size, nullptr, 0);
}

arcturus_engine_kernel* arcturus_engine_kernel_compile_bitcode_stage_in(const void* bitcode, size_t size, const arcturus_engine_constant* constants, unsigned count,
                                                                 const arcturus_engine_stage_in* stageIn) {
    KernelStageInput input;
    if (stageIn != nullptr) {
        for (unsigned i = 0; i < stageIn->num_attributes && i < 31; i++) {
            const auto& a = stageIn->attributes[i];
            input.attributes.push_back(KernelStageInput::Attribute{a.location, a.format, a.offset, a.buffer_index});
        }
        for (unsigned i = 0; i < stageIn->num_layouts && i < 31; i++) {
            const auto& l = stageIn->layouts[i];
            input.layouts.push_back(KernelStageInput::Layout{l.buffer_index, l.stride, l.step_function, l.step_rate});
        }
        input.indexType = stageIn->index_type;
        input.indexBufferIndex = stageIn->index_buffer_index;
    }
    StageInScope scope(stageIn != nullptr ? &input : nullptr);
    arcturus_engine_kernel* k = arcturus_engine_kernel_compile_bitcode_constants(bitcode, size, constants, count);
    if (k != nullptr && stageIn != nullptr) k->stageIn = std::move(input);
    return k;
}

arcturus_engine_kernel* arcturus_engine_kernel_compile_bitcode_constants(const void* bitcode, size_t size, const arcturus_engine_constant* constants, unsigned count) {
    std::string why;
    FunctionConstants with = constantsOf(constants, count);
    std::unique_ptr<CompiledKernel> k = compileAir(bitcode, size, &why, with);
    if (k == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new arcturus_engine_kernel;
    r->kernel = std::move(k);
    r->bitcode.assign(static_cast<const uint8_t*>(bitcode), static_cast<const uint8_t*>(bitcode) + size);
    r->constants = std::move(with);
    return r;
}

arcturus_engine_kernel* arcturus_engine_kernel_compile(arcturus_engine_library* l, const char* function) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    const uint8_t* bytes = nullptr;
    uint64_t length = 0;
    if (f == nullptr || !l->lib.bitcode(*f, &bytes, &length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return nullptr;
    }
    if (f->type != MetalFunction::kKernel) {
        failed(std::string(function) + " is not a kernel (TYPE " + std::to_string(f->type) + "); only those run here yet");
        return nullptr;
    }
    return arcturus_engine_kernel_compile_bitcode(bytes, size_t(length));
}

void arcturus_engine_kernel_free(arcturus_engine_kernel* k) { delete k; }
const char* arcturus_engine_kernel_name(arcturus_engine_kernel* k) { return k->kernel->name.c_str(); }
unsigned arcturus_engine_kernel_resource_count(arcturus_engine_kernel* k) { return unsigned(k->kernel->resources.size()); }

uint64_t arcturus_engine_device_allocated_bytes(arcturus_engine_device* d) { return d != nullptr && d->gpu ? d->gpu->allocatedBytes() : 0; }

int arcturus_engine_argument_buffer_layout(const void* bitcode, size_t size, unsigned set, unsigned* ids, unsigned* offsets, unsigned max) {
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    if (!argumentBufferLayout(bitcode, size, set, &members, &why)) {
        failed(why);
        return -1;
    }
    for (unsigned i = 0; i < members.size() && i < max; i++) {
        if (ids) ids[i] = members[i].first;
        if (offsets) offsets[i] = members[i].second;
    }
    return int(members.size());
}

int arcturus_engine_function_reflection(const void* bitcode, size_t size, char* out, size_t outSize) {
    std::string text, why;
    if (!functionReflection(bitcode, size, &text, &why)) {
        failed(why);
        return -1;
    }
    if (out != nullptr && outSize != 0) {
        const size_t n = std::min(text.size(), outSize - 1);
        memcpy(out, text.data(), n);
        out[n] = 0;
    }
    return int(text.size());
}

int arcturus_engine_kernel_resource(arcturus_engine_kernel* k, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (kind) *kind = unsigned(r.kind);   // Resource::Kind is numbered as arcturus_engine_resource_kind is
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

void arcturus_engine_kernel_threadgroup_size(arcturus_engine_kernel* k, unsigned size[3]) {
    for (int i = 0; i < 3; i++) size[i] = k->kernel->kernel.localSizeVariable ? 0 : k->kernel->kernel.localSize[i];
}

unsigned arcturus_engine_kernel_max_threads(arcturus_engine_kernel* k) {
    const uint32_t has = cpu::isProgram(k->kernel->kernel) ? gThreads.load() : 0;
    return has != 0 ? std::min<uint32_t>(has, compute::kMaxLocalThreads) : compute::kMaxLocalThreads;
}
unsigned arcturus_engine_kernel_execution_width(arcturus_engine_kernel* k) {
    if (cpu::isProgram(k->kernel->kernel)) return gLanes != 0 ? gLanes.load() : cpu::kLanes;
    return k->kernel->kernel.doubleThreadsize ? 128 : 64;
}
unsigned arcturus_engine_kernel_threadgroup_memory(arcturus_engine_kernel* k) { return k->kernel->threadgroupBytes; }

static arcturus_engine_buffer* bufferNewImpl(arcturus_engine_device* d, uint64_t length, bool zero) {
    std::string why;
    auto b = newBuffer(*d->gpu, length ? length : 1, &why, zero);
    if (b == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new arcturus_engine_buffer;
    r->buffer = std::move(b);
    return r;
}

arcturus_engine_buffer* arcturus_engine_buffer_new(arcturus_engine_device* d, uint64_t length) {
    return bufferNewImpl(d, length, true);
}

arcturus_engine_buffer* arcturus_engine_buffer_new_unzeroed(arcturus_engine_device* d, uint64_t length) {
    return bufferNewImpl(d, length, false);
}

void arcturus_engine_buffer_free(arcturus_engine_buffer* b) { delete b; }
void* arcturus_engine_buffer_contents(arcturus_engine_buffer* b) { return b->buffer->contents(); }
uint64_t arcturus_engine_buffer_length(arcturus_engine_buffer* b) { return b->buffer->length(); }
uint64_t arcturus_engine_buffer_gpu_address(arcturus_engine_buffer* b) { return b->buffer->gpuAddress(); }

// --- textures and samplers ---------------------------------------------------------------------------------------------

// a texture made, as the caller holds it; or none, and WHY it was refused for arcturus_engine_error()
static arcturus_engine_texture* handOut(std::shared_ptr<Texture> t, const std::string& why) {
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    return new arcturus_engine_texture{std::move(t)};
}

arcturus_engine_texture* arcturus_engine_texture_new(arcturus_engine_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                               unsigned usage) {
    return arcturus_engine_texture_new_levels(d, type, pixelFormat, width, height, 1, usage);
}

unsigned arcturus_engine_texture_levels(arcturus_engine_texture* t) { return t->texture->levels(); }

arcturus_engine_texture* arcturus_engine_texture_new_3d(arcturus_engine_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth,
                                                  unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k3D;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = depth;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_array(arcturus_engine_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned layers,
                                                     unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DArray;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_layers(arcturus_engine_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned layers, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_layered(arcturus_engine_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                       unsigned layers, unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.mipLevels = levels;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_cube(arcturus_engine_device* d, unsigned pixelFormat, unsigned size, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::kCube;
    desc.format = PixelFormat(pixelFormat);
    desc.width = desc.height = size;
    desc.depth = 6;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_multisample(arcturus_engine_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned samples,
                                                          unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DMultisample;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.samples = samples;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

unsigned arcturus_engine_texture_samples(arcturus_engine_texture* t) { return t->texture->samples(); }
unsigned arcturus_engine_texture_depth(arcturus_engine_texture* t) { return t->texture->depth(); }

// whether T's bytes are a GPU's tiles, which its GPU copies out of and into rows
static bool tiled(const Texture& t) { return t.info().depth && !t.buffer()->bo().gpu().takesJobs(); }

int arcturus_engine_texture_replace_3d(arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, const void* bytes,
                                    uint64_t bytesPerRow, uint64_t bytesPerImage) {
    if (tiled(*t->texture) && d == 1) return arcturus_engine_texture_replace_plane(t, ARCTURUS_ENGINE_PLANE_DEPTH, level, z, x, y, w, h, bytes, bytesPerRow);
    std::string why;
    if (!t->texture->replaceSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

int arcturus_engine_texture_read_3d(arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, void* bytes,
                                 uint64_t bytesPerRow, uint64_t bytesPerImage) {
    if (tiled(*t->texture) && d == 1) return arcturus_engine_texture_read_plane(t, ARCTURUS_ENGINE_PLANE_DEPTH, level, z, x, y, w, h, bytes, bytesPerRow);
    std::string why;
    if (!t->texture->readSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

arcturus_engine_texture* arcturus_engine_texture_new_levels(arcturus_engine_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.mipLevels = levels;
    desc.type = TextureType(type);           // Metal's own numbers, as the header says: an unknown one is refused by name
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

unsigned arcturus_engine_texture_origin(arcturus_engine_texture* t) {
    const Texture& x = *t->texture;
    return x.compressed() ? 3 : x.overBufferRows() ? 2 : x.surface() != 0 ? 1 : 0;
}

arcturus_engine_texture* arcturus_engine_texture_new_compressed(arcturus_engine_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    desc.compressed = true;
    std::string why;
    return handOut(Texture::make(*d->gpu, desc, &why), why);
}

namespace {
arcturus_engine_texture* textureOverSurface(arcturus_engine_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width, unsigned height,
                                         unsigned usage, const Texture::SurfacePlane* chroma) {
    if (plane != 0) {
        failed("plane " + std::to_string(plane) + " of IOSurface " + std::to_string(surfaceId) + ": a single-plane surface (plane 0) is what is served");
        return nullptr;
    }
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::wrapSurface(*d->gpu, surfaceId, desc, &why, chroma), why);
}
}  // namespace

arcturus_engine_texture* arcturus_engine_texture_new_iosurface(arcturus_engine_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                         unsigned height, unsigned usage) {
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, nullptr);
}

arcturus_engine_texture* arcturus_engine_texture_new_iosurface2(arcturus_engine_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                          unsigned height, unsigned usage, uint64_t chromaOffset, unsigned chromaRowBytes) {
    const Texture::SurfacePlane chroma{chromaOffset, chromaRowBytes};
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, &chroma);
}

arcturus_engine_texture* arcturus_engine_texture_new_iosurface_plane(arcturus_engine_device* d, unsigned surfaceId, unsigned pixelFormat, unsigned width,
                                                               unsigned height, unsigned usage, uint64_t planeOffset, unsigned planeRowBytes,
                                                               unsigned planeWidth, unsigned planeHeight, unsigned elementBytes) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    const Texture::PlaneView plane{planeOffset, planeRowBytes, planeWidth, planeHeight, elementBytes};
    return handOut(Texture::wrapSurfacePlane(*d->gpu, surfaceId, desc, plane, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_buffer(arcturus_engine_buffer* b, unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage,
                                                      uint64_t offset, uint64_t bytesPerRow) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    return handOut(Texture::overBuffer(b->buffer, offset, bytesPerRow, desc, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_view(arcturus_engine_texture* t, unsigned pixelFormat, unsigned type, unsigned baseLevel, unsigned levels,
                                                    unsigned baseSlice, unsigned slices) {
    std::string why;
    return handOut(Texture::view(t->texture, PixelFormat(pixelFormat), TextureType(type), baseLevel, levels, baseSlice, slices, &why), why);
}

arcturus_engine_texture* arcturus_engine_texture_new_swizzled(arcturus_engine_texture* t, unsigned red, unsigned green, unsigned blue, unsigned alpha) {
    std::string why;
    const uint8_t s[4] = {uint8_t(red > 255 ? 255 : red), uint8_t(green > 255 ? 255 : green), uint8_t(blue > 255 ? 255 : blue),
                          uint8_t(alpha > 255 ? 255 : alpha)};
    return handOut(Texture::swizzled(t->texture, s, &why), why);
}

int arcturus_engine_texture_plan_bytes(unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth, unsigned levels, unsigned samples,
                                    unsigned usage, uint64_t* bytes) {
    TextureDesc d;
    d.type = TextureType(type);
    d.format = PixelFormat(pixelFormat);
    d.width = width;
    d.height = height;
    d.depth = depth;
    d.mipLevels = levels;
    d.samples = samples;
    d.usage = usage;
    const FormatInfo* info = nullptr;
    uint64_t pitch = 0;
    std::string why;
    if (!Texture::plan(d, &info, &pitch, bytes, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

uint64_t arcturus_engine_texture_allocated_bytes(arcturus_engine_texture* t) { return t->texture->buffer()->length(); }

unsigned arcturus_engine_texture_iosurface(arcturus_engine_texture* t) { return t->texture->surface(); }
uint64_t arcturus_engine_texture_resource_id(arcturus_engine_texture* t) { return t->texture->resourceId(); }
uint64_t arcturus_engine_sampler_resource_id(arcturus_engine_sampler* s) { return s->sampler.id; }

void arcturus_engine_texture_free(arcturus_engine_texture* t) { delete t; }
void arcturus_engine_texture_set_gpu_only(arcturus_engine_texture* t, int on) { t->texture->buffer()->setGpuOnly(on != 0); }
void* arcturus_engine_texture_contents(arcturus_engine_texture* t) { return t->texture->contents(); }
uint64_t arcturus_engine_texture_bytes_per_row(arcturus_engine_texture* t) { return t->texture->bytesPerRow(); }
uint64_t arcturus_engine_texture_gpu_address(arcturus_engine_texture* t) { return t->texture->gpuAddress(); }
unsigned arcturus_engine_texture_width(arcturus_engine_texture* t) { return t->texture->width(); }
unsigned arcturus_engine_texture_height(arcturus_engine_texture* t) { return t->texture->height(); }
unsigned arcturus_engine_texture_format(arcturus_engine_texture* t) { return unsigned(t->texture->format()); }
unsigned arcturus_engine_texture_type(arcturus_engine_texture* t) { return unsigned(t->texture->type()); }
unsigned arcturus_engine_texture_usage(arcturus_engine_texture* t) { return t->texture->usage(); }
unsigned arcturus_engine_texture_bytes_per_pixel(arcturus_engine_texture* t) { return t->texture->info().bytesPerPixel; }
int arcturus_engine_format_block(unsigned pixelFormat, unsigned* blockW, unsigned* blockH, unsigned* bytes) {
    const FormatInfo* f = formatInfo(PixelFormat(pixelFormat));
    if (f == nullptr) {
        failed("pixel format " + std::to_string(pixelFormat) + ": not one of the formats served");
        return 0;
    }
    *blockW = f->blockW;
    *blockH = f->blockH;
    *bytes = f->bytesPerPixel;
    return 1;
}

int arcturus_engine_texture_replace(arcturus_engine_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes, uint64_t bytesPerRow) {
    return arcturus_engine_texture_replace_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

int arcturus_engine_texture_replace_level(arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes,
                                       uint64_t bytesPerRow) {
    if (tiled(*t->texture)) return arcturus_engine_texture_replace_plane(t, ARCTURUS_ENGINE_PLANE_DEPTH, level, 0, x, y, w, h, bytes, bytesPerRow);
    std::string why;
    if (!t->texture->replace(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

int arcturus_engine_buffer_holds_region(arcturus_engine_buffer* b, uint64_t offset, arcturus_engine_texture* t, unsigned w, unsigned h, unsigned d,
                                     uint64_t bytesPerRow, uint64_t bytesPerImage) {
    const uint64_t length = b->buffer->length();
    uint64_t bytes = 0;
    if (!t->texture->sourceBytes(w, h, d, bytesPerRow, bytesPerImage, &bytes) || offset > length || bytes > length - offset) {
        failed("a copy of " + std::to_string(w) + " x " + std::to_string(h) + " x " + std::to_string(std::max(d, 1u)) + " " + t->texture->info().name +
               " from offset " + std::to_string(offset) + " of a " + std::to_string(length) + "-byte buffer, rows " + std::to_string(bytesPerRow) +
               " and images " + std::to_string(bytesPerImage) + " bytes apart: it reads past the buffer");
        return -1;
    }
    return 0;
}

int arcturus_engine_texture_read(arcturus_engine_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes, uint64_t bytesPerRow) {
    return arcturus_engine_texture_read_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

int arcturus_engine_texture_read_level(arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes,
                                    uint64_t bytesPerRow) {
    if (tiled(*t->texture)) return arcturus_engine_texture_read_plane(t, ARCTURUS_ENGINE_PLANE_DEPTH, level, 0, x, y, w, h, bytes, bytesPerRow);
    std::string why;
    if (!t->texture->read(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

arcturus_engine_sampler* arcturus_engine_sampler_new(arcturus_engine_device*, const struct arcturus_engine_sampler_desc* c) {
    SamplerDesc d;
    d.minFilter = c->min_filter;
    d.magFilter = c->mag_filter;
    d.mipFilter = c->mip_filter;
    d.sAddress = c->s_address;
    d.tAddress = c->t_address;
    d.rAddress = c->r_address;
    d.normalizedCoordinates = c->normalized_coordinates != 0;
    d.lodMinClamp = c->lod_min_clamp;
    d.lodMaxClamp = c->lod_max_clamp;
    d.maxAnisotropy = c->max_anisotropy;
    d.compareFunction = c->compare_function;
    d.borderColor = c->border_color;
    auto* r = new arcturus_engine_sampler;
    std::string why;
    if (!makeSampler(d, &r->sampler, &why)) {
        delete r;
        failed(why);
        return nullptr;
    }
    return r;
}

void arcturus_engine_sampler_free(arcturus_engine_sampler* s) { delete s; }
const uint32_t* arcturus_engine_sampler_words(arcturus_engine_sampler* s) { return s->sampler.words; }

int arcturus_engine_kernel_resource_texture(arcturus_engine_kernel* k, unsigned i, unsigned* textureType, unsigned* element, unsigned* access) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (r.kind != Resource::kTexture && r.kind != Resource::kImage && r.kind != Resource::kSampler) return -1;
    // MTLTextureType's numbers (MTLTexture.h) from the dimension the instructions address: 1D 0 / 1DArray 1, 2D 2 /
    // 2DArray 3, Cube 5 / CubeArray 6, 3D 7; ~0u for a sampler or a declared texture no instruction touches
    unsigned type = ~0u;
    switch (r.textureDim) {
    case kTexDim1D: type = r.textureArray ? 1 : 0; break;
    case kTexDim2D: type = r.textureArray ? 3 : 2; break;
    case kTexDimCube: type = r.textureArray ? 6 : 5; break;
    case kTexDim3D: type = 7; break;
    default: break;
    }
    // the access the instructions make, when they address the index (Kernel::textures); the declaration's otherwise
    unsigned bits = (r.read ? 1u : 0u) | (r.write ? 2u : 0u);
    if (r.kind != Resource::kSampler && r.index < kMaxTextureSlots) {
        const KernelTexture& t = k->kernel->kernel.textures[r.index];
        if (t.kind != kTexNone) bits = (t.read ? 1u : 0u) | (t.write ? 2u : 0u);
    }
    if (textureType) *textureType = type;
    if (element) *element = r.element;
    if (access) *access = bits;
    return 0;
}

arcturus_engine_queue* arcturus_engine_queue_new(arcturus_engine_device* d) {
    std::string why;
    auto q = CommandQueue::make(*d->gpu, &why);
    if (q == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new arcturus_engine_queue;
    r->queue = std::move(q);
    return r;
}

void arcturus_engine_queue_free(arcturus_engine_queue* q) {
    // (freed inside a deferred job's completion handler: the deferrer's reference to the graveyard, as arcturus_engine_cb_free
    // does, should it be the last; the CommandQueue itself goes with its last command buffer, wherever that is)
    if (q->deferrer != nullptr && q->deferrer->mine()) Deferrer::retire(std::move(q->deferrer));
    delete q;
}

void arcturus_engine_queue_set_deferred(arcturus_engine_queue* q, int on) {
    if (on && q->deferrer == nullptr) q->deferrer = std::make_shared<Deferrer>();
    if (!on) q->deferrer.reset();
}

arcturus_engine_cb* arcturus_engine_cb_new(arcturus_engine_queue* q) {
    auto* r = new arcturus_engine_cb;
    r->cb = q->queue->commandBuffer();
    r->deferrer = q->deferrer;
    return r;
}

void arcturus_engine_cb_free(arcturus_engine_cb* cb) {
    syncOne(cb);
    // one in flight is waited for first: its callback is handed this very pointer. One already completed is not, and
    // must not be: the last reference may go inside its own callback (an Objective-C object released there), and
    // waiting there for the end of what is running would wait forever.
    CommandBuffer::Status s = cb->cb->status();
    if (s == CommandBuffer::kCommitted || s == CommandBuffer::kScheduled) {
        cb->cb->waitUntilCompleted();
    }
    if (cb->deferrer != nullptr && cb->deferrer->mine()) {
        // freed from inside a deferred job, on the deferrer's own thread: hand its reference to the graveyard so that
        // delete cb below cannot drop the last one here and join the worker thread to itself
        Deferrer::retire(std::move(cb->deferrer));
    }
    delete cb;
}

int arcturus_engine_cb_copy(arcturus_engine_cb* cb, arcturus_engine_buffer* from, uint64_t fromOffset, arcturus_engine_buffer* to,
                         uint64_t toOffset, uint64_t length) {
    syncAll(cb);
    if (!cb->cb->copy(*from->buffer, fromOffset, *to->buffer, toOffset, length)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    // the buffers live until the GPU is done with them, whatever the caller frees meanwhile
    cb->cb->keep(from->buffer);
    cb->cb->keep(to->buffer);
    return 0;
}

int arcturus_engine_cb_fill(arcturus_engine_cb* cb, arcturus_engine_buffer* b, uint64_t offset, uint64_t length, uint8_t value) {
    syncAll(cb);
    if (!cb->cb->fill(*b->buffer, offset, length, value)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keep(b->buffer);
    return 0;
}

extern "C++" {
namespace {
// The engine's own functions, which it carries as bitcode (tests/shaders), compiled as they are first asked for and
// kept: a program of window_vs and a fragment function that writes a depth, one for each set of its constants, and a
// kernel; for each GPU the process has opened (one over Vulkan and the fake one, in the tests).
template <typename Made> struct Own {
    Target target;
    const uint8_t* bitcode;
    uint64_t constants[2];
    Made* made;
};
template <typename Made, typename Make> Made* ownOf(const uint8_t* bitcode, uint64_t c0, uint64_t c1, Make make) {
    static std::mutex mu;
    static auto* kept = new std::vector<Own<Made>>;
    std::lock_guard<std::mutex> lock(mu);
    for (const Own<Made>& o : *kept) {
        if (o.target == target() && o.bitcode == bitcode && o.constants[0] == c0 && o.constants[1] == c1) return o.made;
    }
    Made* m = make();
    if (m != nullptr) kept->push_back({target(), bitcode, {c0, c1}, m});
    return m;
}
arcturus_engine_program* ownProgram(const uint8_t* fs, size_t size, const arcturus_engine_constant* constants, unsigned count) {
    return ownOf<arcturus_engine_program>(fs, count > 0 ? constants[0].bits : 0, count > 1 ? constants[1].bits : 0, [&] {
        return arcturus_engine_program_new_bitcode_constants(kernels::window_vs_bc, sizeof kernels::window_vs_bc, nullptr, 0, fs, size, constants, count, 0);
    });
}
arcturus_engine_kernel* ownKernelOf(const uint8_t* bitcode, size_t size) {
    return ownOf<arcturus_engine_kernel>(bitcode, 0, 0, [&] { return arcturus_engine_kernel_compile_bitcode(bitcode, size); });
}
// a few words for one of them, in a buffer that lives as long as the work that reads it
std::unique_ptr<arcturus_engine_buffer> ownWords(arcturus_engine_cb* cb, const uint32_t* words, size_t count) {
    std::string why;
    auto b = std::make_unique<arcturus_engine_buffer>();
    b->buffer = newBuffer(cb->cb->gpu(), 4 * count, &why, false);
    if (b->buffer == nullptr || b->buffer->contents() == nullptr) return failed(why), nullptr;
    memcpy(b->buffer->contents(), words, 4 * count);
    return b;
}

// Copies of depth textures. They are tiled, as the hardware has every depth buffer, so there are no rows for the 2D
// engine's copy: into one they are drawn, and out of one into a buffer a kernel writes them.
int leftOut(arcturus_engine_cb* cb, const std::string& why) {
    failed("a copy of a depth texture: " + why);
    return arcturus_engine_cb_refuse(cb, arcturus_engine_error());
}
const char* outsideDepth(const Texture& t, unsigned level, const render::BlitRect& r) {
    if (t.samples() != 1) return "one sample is what is copied";
    if (level >= t.levels() || r.slice >= t.slices()) return "a level or a slice it has not";
    const TextureLevel l = t.level(level);
    return r.w == 0 || r.h == 0 || uint64_t(r.x) + r.w > l.width || uint64_t(r.y) + r.h > l.height ? "a rectangle outside it or empty" : nullptr;
}
// T as a shader of ours reads it, a plain 2D one: a layer of an array is one by itself. Null with the reason.
std::shared_ptr<Texture> flatDepth(const std::shared_ptr<Texture>& t, unsigned level, unsigned slice) {
    if (t->type() == TextureType::k2D && level == 0) return t;
    std::string why;
    std::shared_ptr<Texture> one = Texture::view(t, t->format(), TextureType::k2D, level, 1, slice, 1, &why);
    if (one == nullptr) failed(why);
    return one;
}
// FS over the rectangle D of TO, whose depths it writes
int drawDepths(arcturus_engine_cb* cb, arcturus_engine_program* p, arcturus_engine_texture* to, unsigned level, const render::BlitRect& d,
               arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count, arcturus_engine_texture* from) {
    const TextureLevel l = to->texture->level(level);
    arcturus_engine_render_pass pass{};
    pass.depth = to, pass.depth_level = level, pass.depth_slice = d.slice, pass.depth_store_action = 1;
    pass.depth_load_action = d.w == l.width && d.h == l.height ? 0 : 1;
    pass.depth_state_set = 1, pass.depth_compare = 7, pass.depth_write = 1;
    const arcturus_engine_viewport whole{0, 0, double(l.width), double(l.height), 0, 1};
    const arcturus_engine_scissor there{d.x, d.y, d.w, d.h};
    return arcturus_engine_cb_draw2(cb, p, &pass, &whole, &there, 3, 0, 3, 1, nullptr, nullptr, 0, buffers, offsets, count, &from, from != nullptr, nullptr, 0);
}
// The stencil's bytes as a shader reads them. Null with the reason.
std::shared_ptr<Texture> flatStencil(const std::shared_ptr<Texture>& t) {
    std::string why;
    std::shared_ptr<Texture> s = Texture::view(t, PixelFormat::kX32Stencil8, t->samples() > 1 ? TextureType::k2DMultisample : TextureType::k2D, 0, 1, 0, 1, &why);
    if (s == nullptr) failed(why);
    return s;
}
// FS (rows_stencil_fs, copy_stencil_fs, resolve_stencil_fs) over the rectangle D of TO, whose stencil is made what it reads out
// of ROWS or the COUNT textures FROM: zeros first, and then a draw a bit. HOW is its words, the last of them the bit
int drawStencils(arcturus_engine_cb* cb, arcturus_engine_program* p, arcturus_engine_texture* to, const render::BlitRect& d, std::array<uint32_t, 4> how,
                 arcturus_engine_buffer* rows, uint64_t offset, arcturus_engine_texture* const* from, unsigned count) {
    constexpr uint32_t kApart = 64;       // (words: where a constant buffer may begin)
    std::array<uint32_t, 9 * kApart> all{};
    for (uint32_t i = 0; i < 9; i++) how[3] = 8 - i, memcpy(&all[i * kApart], how.data(), sizeof how);
    const std::unique_ptr<arcturus_engine_buffer> words = ownWords(cb, all.data(), all.size());
    if (words == nullptr) return leftOut(cb, arcturus_engine_error());
    const TextureLevel l = to->texture->level(0);
    arcturus_engine_render_pass pass{};
    pass.depth = pass.stencil = to;
    pass.depth_load_action = pass.stencil_load_action = pass.depth_store_action = pass.stencil_store_action = 1;
    pass.depth_state_set = 1, pass.depth_compare = 7, pass.stencil_state_set = 1;
    const arcturus_engine_viewport whole{0, 0, double(l.width), double(l.height), 0, 1};
    const arcturus_engine_scissor there{d.x, d.y, d.w, d.h};
    for (uint32_t i = 0; i < 9; i++) {
        pass.stencil_front = pass.stencil_back = {7, 2, 2, 2, 0xff, i == 0 ? 0xffu : 1u << (8 - i)};    // (Always, Replace)
        pass.stencil_front_reference = pass.stencil_back_reference = i == 0 ? 0 : 0xff;
        arcturus_engine_buffer* both[2] = {rows, words.get()};
        const uint64_t offsets[2] = {offset, 4ull * i * kApart};
        const unsigned first = rows == nullptr;
        if (arcturus_engine_cb_draw2(cb, p, &pass, &whole, &there, 3, 0, 3, 1, nullptr, nullptr, 0, both + first, offsets + first, 2 - first, from, count, nullptr,
                                  0) != 0) {
            return -1;
        }
    }
    return 0;
}
int copyDepth(arcturus_engine_cb* cb, arcturus_engine_texture* from, unsigned fromLevel, const render::BlitRect& s, arcturus_engine_texture* to, unsigned toLevel,
              const render::BlitRect& d) {
    const Texture &f = *from->texture, &t = *to->texture;
    const char* why = outsideDepth(f, fromLevel, s);
    if (why == nullptr) why = outsideDepth(t, toLevel, d);
    if (why == nullptr && (d.w != s.w || d.h != s.h)) why = "a copy keeps its size";
    if (why == nullptr && &f == &t && fromLevel == toLevel && s.slice == d.slice) why = "from an image into itself";
    const bool stencil = f.info().stencil;
    if (why == nullptr && stencil != t.info().stencil) why = "one of the two has a stencil, which would be left behind";
    if (why == nullptr && stencil && (fromLevel | toLevel | s.slice | d.slice) != 0) why = "a stencil is its texture's first level and slice alone";
    if (why != nullptr) return leftOut(cb, why);
    arcturus_engine_texture flat;
    flat.texture = flatDepth(from->texture, fromLevel, s.slice);
    arcturus_engine_program* p = flat.texture != nullptr ? ownProgram(kernels::copy_depth_fs_bc, sizeof kernels::copy_depth_fs_bc, nullptr, 0) : nullptr;
    const uint32_t shift[2] = {s.x - d.x, s.y - d.y};
    const std::unique_ptr<arcturus_engine_buffer> words = p != nullptr ? ownWords(cb, shift, 2) : nullptr;
    if (words == nullptr) return leftOut(cb, arcturus_engine_error());
    arcturus_engine_buffer* one[1] = {words.get()};
    const uint64_t zero = 0;
    const int drawn = drawDepths(cb, p, to, toLevel, d, one, &zero, 1, &flat);
    if (drawn != 0 || !stencil) return drawn;
    arcturus_engine_texture bytes;
    bytes.texture = flatStencil(from->texture);
    p = bytes.texture != nullptr ? ownProgram(kernels::copy_stencil_fs_bc, sizeof kernels::copy_stencil_fs_bc, nullptr, 0) : nullptr;
    if (p == nullptr) return leftOut(cb, arcturus_engine_error());
    arcturus_engine_texture* const read = &bytes;
    return drawStencils(cb, p, to, d, {shift[0], shift[1], 0, 0}, nullptr, 0, &read, 1);
}
// what a plane's rows in a buffer are: ARCTURUS_ENGINE_PLANE_*
struct PlaneRows {
    uint32_t bytes;               // of a texel
    const char* are;
    const uint8_t *out, *in;      // the kernel that writes them, the fragment stage that draws them
    size_t outBytes, inBytes;
};
#define ARCTURUS_ENGINE_ROWS(BYTES, ARE, OUT, IN) {BYTES, ARE, kernels::OUT##_bc, kernels::IN##_bc, sizeof kernels::OUT##_bc, sizeof kernels::IN##_bc}
const PlaneRows kPlaneRows[] = {
    ARCTURUS_ENGINE_ROWS(4, "floats", depth_rows, rows_depth_fs),
    ARCTURUS_ENGINE_ROWS(2, "16-bit depths", depth16_rows, rows_depth16_fs),
    ARCTURUS_ENGINE_ROWS(1, "stencil bytes", stencil_rows, rows_stencil_fs),
};
#undef ARCTURUS_ENGINE_ROWS
int copyPlaneRows(arcturus_engine_cb* cb, arcturus_engine_buffer* rows, uint64_t offset, uint64_t bytesPerRow, arcturus_engine_texture* t, unsigned plane,
                  unsigned level, const render::BlitRect& r, bool intoTexture) {
    const FormatInfo& f = t->texture->info();
    const bool stencil = plane == ARCTURUS_ENGINE_PLANE_STENCIL;
    if (plane > ARCTURUS_ENGINE_PLANE_STENCIL || !f.depth || (stencil && !f.stencil)) return leftOut(cb, std::string("a ") + f.name + " texture has no plane " + std::to_string(plane));
    const char* why = outsideDepth(*t->texture, level, r);
    if (why == nullptr && stencil && (level | r.slice) != 0) why = "a stencil is its texture's first level and slice alone";
    if (why != nullptr) return leftOut(cb, why);
    const PlaneRows& of = kPlaneRows[plane];
    const uint64_t across = uint64_t(of.bytes) * r.w, row = r.h > 1 ? bytesPerRow : across, length = rows->buffer->length();
    if (offset % of.bytes != 0 || row % of.bytes != 0 || row < across || row / of.bytes > UINT32_MAX || offset > length || r.h - 1 > (length - offset) / row ||
        (r.h - 1) * row + across > length - offset) {
        return leftOut(cb, std::to_string(r.h) + " rows of " + std::to_string(r.w) + " " + of.are + ", " + std::to_string(row) + " bytes apart at " +
                               std::to_string(offset) + ", do not lie in the buffer's " + std::to_string(length) + " bytes");
    }
    // A binding begins at a whole word: what is left of OFFSET is texels, added to the first of each row. (The rows then begin
    // up to three texels early, which nothing reads.)
    const uint32_t texels = uint32_t(row / of.bytes), early = uint32_t(offset % 4) / of.bytes;
    const uint64_t offsets[2] = {offset & ~uint64_t(3), 0};
    if (intoTexture) {
        arcturus_engine_program* p = ownProgram(of.in, of.inBytes, nullptr, 0);
        if (p == nullptr) return leftOut(cb, arcturus_engine_error());
        const uint32_t how[4] = {r.x - early, r.y, texels, 0};
        if (stencil) return drawStencils(cb, p, t, r, {how[0], how[1], how[2], 0}, rows, offsets[0], nullptr, 0);
        const std::unique_ptr<arcturus_engine_buffer> words = ownWords(cb, how, 4);
        if (words == nullptr) return leftOut(cb, arcturus_engine_error());
        arcturus_engine_buffer* both[2] = {rows, words.get()};
        return drawDepths(cb, p, t, level, r, both, offsets, 2, nullptr);
    }
    arcturus_engine_texture flat;
    flat.texture = stencil ? flatStencil(t->texture) : flatDepth(t->texture, level, r.slice);
    arcturus_engine_kernel* k = flat.texture != nullptr ? ownKernelOf(of.out, of.outBytes) : nullptr;
    const uint32_t how[8] = {r.x, r.y, r.w, r.h, texels, early, 0, 0};
    const std::unique_ptr<arcturus_engine_buffer> words = k != nullptr ? ownWords(cb, how, 8) : nullptr;
    if (words == nullptr) return leftOut(cb, arcturus_engine_error());
    const unsigned groups[3] = {(r.w + 7) / 8, (r.h + 7) / 8, 1}, local[3] = {8, 8, 1};
    arcturus_engine_buffer* both[2] = {rows, words.get()};
    arcturus_engine_texture* one = &flat;
    return arcturus_engine_cb_dispatch2(cb, k, groups, local, both, offsets, 2, &one, 1, nullptr, 0);
}
// The caller's own rows of a plane, into the texture or out of it: through a buffer, by a command buffer of a queue made for
// it, which is waited for. (A queue's completion handlers run on that queue's own thread, so that this may be called in one.)
int moveRows(arcturus_engine_texture* t, unsigned plane, unsigned level, const render::BlitRect& r, uint8_t* bytes, uint64_t bytesPerRow, bool intoTexture) {
    const char* why = plane > ARCTURUS_ENGINE_PLANE_STENCIL || !t->texture->info().depth ? "it has no such plane" : outsideDepth(*t->texture, level, r);
    const uint64_t across = why == nullptr ? uint64_t(kPlaneRows[plane].bytes) * r.w : 0, row = (across + 3) & ~uint64_t(3);
    if (why == nullptr && r.h > 1 && bytesPerRow < across) why = "the caller's rows are nearer one another than they are long";
    if (why != nullptr) return failed(std::string("the rows of a ") + t->texture->info().name + " texture: " + why), -1;
    std::string reason;
    arcturus_engine_queue q;
    arcturus_engine_buffer rows;
    q.queue = CommandQueue::make(t->texture->buffer()->bo().gpu(), &reason);
    if (q.queue != nullptr) rows.buffer = newBuffer(q.queue->gpu(), row * r.h, &reason, false);
    auto* const at = rows.buffer != nullptr ? static_cast<uint8_t*>(rows.buffer->contents()) : nullptr;
    if (at == nullptr) return failed(reason), -1;
    if (intoTexture) {
        for (uint32_t i = 0; i < r.h; i++) memcpy(at + i * row, bytes + i * bytesPerRow, across);
    }
    arcturus_engine_cb* cb = arcturus_engine_cb_new(&q);
    int moved = copyPlaneRows(cb, &rows, 0, row, t, plane, level, r, intoTexture);
    if (moved == 0) {
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) failed(arcturus_engine_cb_error(cb)), moved = -1;
    }
    arcturus_engine_cb_free(cb);
    if (moved == 0 && !intoTexture) {
        for (uint32_t i = 0; i < r.h; i++) memcpy(bytes + i * bytesPerRow, at + i * row, across);
    }
    return moved;
}
}  // namespace
}  // extern "C++"

int arcturus_engine_texture_replace_plane(arcturus_engine_texture* t, unsigned plane, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned w,
                                       unsigned h, const void* bytes, uint64_t bytesPerRow) {
    return moveRows(t, plane, level, {x, y, w, h, slice}, static_cast<uint8_t*>(const_cast<void*>(bytes)), bytesPerRow, true);
}

int arcturus_engine_texture_read_plane(arcturus_engine_texture* t, unsigned plane, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned w,
                                    unsigned h, void* bytes, uint64_t bytesPerRow) {
    return moveRows(t, plane, level, {x, y, w, h, slice}, static_cast<uint8_t*>(bytes), bytesPerRow, false);
}

static int blitRects(arcturus_engine_cb* cb, arcturus_engine_texture* from, unsigned fromLevel, render::BlitRect s, arcturus_engine_texture* to, unsigned toLevel,
                     render::BlitRect d, bool linear) {
    if (from->texture->info().depth && to->texture->info().depth && from->texture->samples() == 1) return copyDepth(cb, from, fromLevel, s, to, toLevel, d);
    syncAll(cb);
    if (!cb->cb->blit(*from->texture, fromLevel, s, *to->texture, toLevel, d, linear)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(from->texture);
    cb->cb->keepAlive(to->texture);
    return 0;
}

int arcturus_engine_cb_blit(arcturus_engine_cb* cb, arcturus_engine_texture* from, unsigned fromLevel, unsigned sx, unsigned sy, unsigned sw, unsigned sh,
                         arcturus_engine_texture* to, unsigned toLevel, unsigned dx, unsigned dy, unsigned dw, unsigned dh, int linear) {
    return blitRects(cb, from, fromLevel, render::BlitRect{sx, sy, sw, sh}, to, toLevel, render::BlitRect{dx, dy, dw, dh}, linear != 0);
}

int arcturus_engine_cb_copy_slice(arcturus_engine_cb* cb, arcturus_engine_texture* from, unsigned fromSlice, unsigned fromLevel, unsigned sx, unsigned sy,
                               unsigned w, unsigned h, arcturus_engine_texture* to, unsigned toSlice, unsigned toLevel, unsigned dx, unsigned dy) {
    return blitRects(cb, from, fromLevel, render::BlitRect{sx, sy, w, h, fromSlice}, to, toLevel, render::BlitRect{dx, dy, w, h, toSlice}, false);
}

static int copyRows(arcturus_engine_cb* cb, arcturus_engine_buffer* b, const CommandBuffer::RowsCopy& c, arcturus_engine_texture* t, bool intoTexture) {
    syncAll(cb);
    if (!cb->cb->copyRows(c, intoTexture)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keep(b->buffer);
    cb->cb->keepAlive(t->texture);
    return 0;
}

int arcturus_engine_cb_copy_rows_in(arcturus_engine_cb* cb, arcturus_engine_buffer* b, uint64_t offset, uint64_t bytesPerRow, uint64_t bytesPerImage,
                                  arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d) {
    if (t->texture->info().depth) {
        if (d != 1) return leftOut(cb, "one image at a time is what is served");
        return copyPlaneRows(cb, b, offset, bytesPerRow, t, ARCTURUS_ENGINE_PLANE_DEPTH, level, {x, y, w, h, z}, true);
    }
    return copyRows(cb, b, {b->buffer.get(), offset, bytesPerRow, bytesPerImage, t->texture.get(), level, d, {x, y, w, h, z}}, t, true);
}

int arcturus_engine_cb_copy_rows_out(arcturus_engine_cb* cb, arcturus_engine_buffer* b, uint64_t offset, uint64_t bytesPerRow, uint64_t bytesPerImage,
                                  arcturus_engine_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d) {
    if (t->texture->info().depth) {
        if (d != 1) return leftOut(cb, "one image at a time is what is served");
        return copyPlaneRows(cb, b, offset, bytesPerRow, t, ARCTURUS_ENGINE_PLANE_DEPTH, level, {x, y, w, h, z}, false);
    }
    return copyRows(cb, b, {b->buffer.get(), offset, bytesPerRow, bytesPerImage, t->texture.get(), level, d, {x, y, w, h, z}}, t, false);
}

int arcturus_engine_cb_copy_plane_in(arcturus_engine_cb* cb, arcturus_engine_buffer* b, uint64_t offset, uint64_t bytesPerRow, arcturus_engine_texture* t, unsigned plane,
                                   unsigned level, unsigned x, unsigned y, unsigned slice, unsigned w, unsigned h) {
    return copyPlaneRows(cb, b, offset, bytesPerRow, t, plane, level, {x, y, w, h, slice}, true);
}

int arcturus_engine_cb_copy_plane_out(arcturus_engine_cb* cb, arcturus_engine_buffer* b, uint64_t offset, uint64_t bytesPerRow, arcturus_engine_texture* t, unsigned plane,
                                    unsigned level, unsigned x, unsigned y, unsigned slice, unsigned w, unsigned h) {
    return copyPlaneRows(cb, b, offset, bytesPerRow, t, plane, level, {x, y, w, h, slice}, false);
}

unsigned arcturus_engine_texture_slices(arcturus_engine_texture* t) { return t->texture->slices(); }

int arcturus_engine_cb_blit_rotated(arcturus_engine_cb* cb, arcturus_engine_texture* from, arcturus_engine_texture* to, unsigned rotation) {
    syncAll(cb);
    render::Options o;
    o.rotate2d = uint8_t(rotation > 5 ? 6 : rotation);   // (a value past 5 still refused by encodeBlit, not wrapped into range)
    const Texture &f = *from->texture, &t = *to->texture;
    if (!cb->cb->blit(f, 0, render::BlitRect{0, 0, f.width(), f.height()}, t, 0, render::BlitRect{0, 0, t.width(), t.height()}, false, o)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(from->texture);
    cb->cb->keepAlive(to->texture);
    return 0;
}

void arcturus_engine_cb_skip_refused(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setSkipRefused(on != 0); });
    cb->cb->setSkipRefused(on != 0);
}

void arcturus_engine_cb_set_profile(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfile(on != 0); });
    cb->cb->setProfile(on != 0);
}

int arcturus_engine_cb_pass_time(arcturus_engine_cb* cb, unsigned i, unsigned* kind, unsigned* width, unsigned* height, unsigned* draws, double* us) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return i == 0 ? 0 : -1;
    if (kind) *kind = t[i].kind;
    if (width) *width = t[i].width;
    if (height) *height = t[i].height;
    if (draws) *draws = t[i].draws;
    if (us) *us = t[i].us;
    return int(t.size());
}

void arcturus_engine_cb_counts(arcturus_engine_cb* cb, unsigned* passes, unsigned* draws, unsigned* dispatches, unsigned* copies, unsigned* clears) {
    syncOne(cb);
    const CommandBuffer::Counts& c = cb->cb->counts();
    if (passes) *passes = c.passes;
    if (draws) *draws = c.draws;
    if (dispatches) *dispatches = c.dispatches;
    if (copies) *copies = c.copies;
    if (clears) *clears = c.clears;
}

void arcturus_engine_cb_set_gmem(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmem(on != 0); });
    cb->cb->setGmem(on != 0);
}

void arcturus_engine_cb_set_gmem_off(arcturus_engine_cb* cb, unsigned bits) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, bits] { cb->cb->setGmemOff(bits); });
    cb->cb->setGmemOff(bits);
}
void arcturus_engine_cb_set_statics_exclude(arcturus_engine_cb* cb, uint32_t blocks) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, blocks] { cb->cb->setStaticsExclude(blocks); });
    cb->cb->setStaticsExclude(blocks);
}

void arcturus_engine_cb_set_gmem_tuned(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemTuned(on != 0); });
    cb->cb->setGmemTuned(on != 0);
}

void arcturus_engine_cb_set_covers(arcturus_engine_cb* cb) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb] { cb->cb->setCovers(); });
    cb->cb->setCovers();
}

unsigned arcturus_engine_cb_hidden_draws(arcturus_engine_cb* cb) { return cb->cb->hiddenDraws(); }

void arcturus_engine_cb_set_gmem_min_draws(arcturus_engine_cb* cb, unsigned draws) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, draws] { cb->cb->setGmemMinDraws(draws); });
    cb->cb->setGmemMinDraws(draws);
}

void arcturus_engine_cb_set_gmem_max_tiles(arcturus_engine_cb* cb, unsigned tiles) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, tiles] { cb->cb->setGmemMaxTiles(tiles); });
    cb->cb->setGmemMaxTiles(tiles);
}

void arcturus_engine_cb_set_gmem_binning(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemBinning(on != 0); });
    cb->cb->setGmemBinning(on != 0);
}

void arcturus_engine_cb_set_null_fs_textures(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setNullFsTextures(on != 0); });
    cb->cb->setNullFsTextures(on != 0);
}

void arcturus_engine_cb_set_profile_draws(arcturus_engine_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfileDraws(on != 0); });
    cb->cb->setProfileDraws(on != 0);
}

int arcturus_engine_cb_draw_place(arcturus_engine_cb* cb, unsigned i, unsigned* pass, unsigned area[4]) {
    syncOne(cb);
    if (cb->drawTimes.empty()) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return -1;
    if (pass) *pass = cb->drawTimes[i].pass;
    for (int k = 0; area != nullptr && k < 4; k++) area[k] = cb->drawTimes[i].area[k];
    return int(cb->drawTimes.size());
}

int arcturus_engine_cb_draw_time(arcturus_engine_cb* cb, unsigned i, const char** name, double* us) {
    syncOne(cb);
    if (cb->drawTimes.empty() || i == 0) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return i == 0 ? 0 : -1;
    if (name) *name = cb->drawTimes[i].name.c_str();
    if (us) *us = cb->drawTimes[i].us;
    return int(cb->drawTimes.size());
}

unsigned arcturus_engine_cb_binned_passes(arcturus_engine_cb* cb) {
    syncOne(cb);
    return cb->cb->counts().binnedPasses;
}

void arcturus_engine_cb_gmem_counts(arcturus_engine_cb* cb, unsigned* passes, unsigned* tiles) {
    syncOne(cb);
    if (passes) *passes = cb->cb->counts().gmemPasses;
    if (tiles) *tiles = cb->cb->counts().tiles;
}

const char* arcturus_engine_cb_gmem_refusal(arcturus_engine_cb* cb) {
    syncOne(cb); return cb->cb->gmemRefusal().c_str(); }

const char* arcturus_engine_cb_pass_sysmem_why(arcturus_engine_cb* cb, unsigned i) {
    syncOne(cb); return cb->cb->passSysmemWhy(i); }

int arcturus_engine_cb_pass_attachments(arcturus_engine_cb* cb, unsigned i, unsigned* attached, unsigned* touched) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return -1;
    *attached = t[i].attached;
    *touched = t[i].touched;
    return 0;
}

const char* arcturus_engine_cb_pass_reader(arcturus_engine_cb* cb, unsigned i) {
    syncOne(cb);
    return cb->cb->passReader(i);
}

int arcturus_engine_cb_pass_fetches(arcturus_engine_cb* cb, unsigned i, unsigned* fetches, unsigned* barriers) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return -1;
    *fetches = t[i].fetches;
    *barriers = t[i].barriers;
    return 0;
}

int arcturus_engine_cb_pass_tiles(arcturus_engine_cb* cb, unsigned i) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    return i < t.size() ? int(t[i].tiles) : -1;
}

int arcturus_engine_cb_refuse(arcturus_engine_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuseWork(w); });
        return -1;
    }
    cb->cb->refuseWork(why != nullptr ? why : "refused");
    return -1;
}

unsigned arcturus_engine_cb_skipped(arcturus_engine_cb* cb, const char** last) {
    syncOne(cb);
    if (last != nullptr) *last = cb->cb->lastSkipped().c_str();
    return cb->cb->skipped();
}

int arcturus_engine_cb_generate_mipmaps(arcturus_engine_cb* cb, arcturus_engine_texture* t) {
    syncAll(cb);
    if (!cb->cb->generateMipmaps(*t->texture)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(t->texture);
    return 0;
}

namespace {
// the dispatches' shared half: the bindings from the C tables, the dispatch itself (DO), and what has to live until
// the GPU is done with it. GRID, for a kernel compiled for uneven grids: its words from kGridWordsAt on
using GridWords = std::array<uint32_t, kRuntimeWords - kGridWordsAt>;
int dispatchWith(arcturus_engine_cb* cb, const std::shared_ptr<CompiledKernel>& kernel, const GridWords* grid, arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                 arcturus_engine_texture* const* textures, unsigned textureCount, arcturus_engine_sampler* const* samplers, unsigned samplerCount,
                 const std::function<bool(const Bindings&)>& dispatch) {
    Bindings b;
    b.buffers.resize(count);
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) {
            b.buffers[i] = Binding{buffers[i]->buffer.get(), offsets != nullptr ? offsets[i] : 0};
        }
    }
    b.textures.resize(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) b.textures[i] = textures[i]->texture.get();
    }
    b.samplers.resize(samplerCount, nullptr);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers[i] != nullptr) b.samplers[i] = &samplers[i]->sampler;
    }
    // the kernel's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : kernel->inlineSamplers) {
        if (b.samplers.size() <= index) b.samplers.resize(index + 1, nullptr);
        b.samplers[index] = &sampler;
    }
    // the encoder's threadgroup memory goes past the kernel's static arrays, where the front end put the argument
    if (kernel->hasThreadgroupArg) {
        // end to end from the base, in index order, each 16-aligned (Metal's own rule for the lengths)
        uint32_t at = kernel->threadgroupArgBase;
        const uint32_t args = std::max(kernel->numThreadgroupArgs, 1u);
        for (uint32_t i = 0; i < args && i < 8; i++) {
            if (i != 0) b.threadgroupBases.push_back(at);
            const uint32_t length = i == 0 ? cb->threadgroupLength : cb->threadgroupLengths[i];
            at += (length + 15) / 16 * 16;
        }
        b.sharedBytes = at;
        b.threadgroupBasesUbo = kernel->threadgroupBasesUbo;
    }
    // the members of its argument buffers, from what the sets hold, at the indices the front end gave them
    std::vector<std::shared_ptr<const void>> members;
    std::string whyMembers;
    if (!bindArgumentBuffers(kernel->resources, &b, &members, &whyMembers)) {
        failed(whyMembers);
        cb->cb->refuse(whyMembers);
        return -1;
    }
    for (auto& m : members) cb->cb->keepAlive(std::move(m));
    // the addresses of the buffers the kernel compares, after the sets' members are bound (one of them may be one)
    if (!kernel->runtimeAddressBindings.empty()) {
        b.threadgroupBasesUbo = kernel->threadgroupBasesUbo;
        b.threadgroupBases.resize(8 + 2 * kernel->runtimeAddressBindings.size(), 0u);
        for (size_t i = 0; i < kernel->runtimeAddressBindings.size(); i++) {
            const uint32_t at = kernel->runtimeAddressBindings[i];
            const uint64_t address = at < b.buffers.size() && b.buffers[at].buffer != nullptr
                                         ? b.buffers[at].buffer->gpuAddress() + b.buffers[at].offset : 0;
            b.threadgroupBases[8 + 2 * i] = uint32_t(address);
            b.threadgroupBases[9 + 2 * i] = uint32_t(address >> 32);
        }
    }
    if (grid != nullptr && kernel->threadgroupBasesUbo != 0) {
        b.threadgroupBasesUbo = kernel->threadgroupBasesUbo;
        b.threadgroupBases.resize(kRuntimeWords, 0u);
        std::copy(grid->begin(), grid->end(), b.threadgroupBases.begin() + kGridWordsAt);
    }
    if (!dispatch(b)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) cb->cb->keep(buffers[i]->buffer);
    }
    // the textures' memory as the buffers': kept until the GPU is done, whatever the caller frees meanwhile (the
    // dispatch keeps the Buffer already; the Texture object itself is kept so that a freed handle leaves nothing dangling)
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) {
            cb->cb->keep(textures[i]->texture->buffer());
            cb->cb->keepAlive(textures[i]->texture);
        }
    }
    cb->cb->keepAlive(kernel);   // the words the dispatch names live until the GPU is done with them
    return 0;
}

// K's function compiled for grids run in pieces; null, the reason said, when it does not compile
CompiledKernel* unevenOf(arcturus_engine_kernel* k) {
    std::lock_guard<std::mutex> lock(k->mu);
    if (k->uneven == nullptr) {
        StageInScope scope(k->stageIn ? &*k->stageIn : nullptr);
        std::string why;
        k->uneven = compileAir(k->bitcode.data(), k->bitcode.size(), &why, k->constants, true);
        if (k->uneven == nullptr) failed(why);
    }
    return k->uneven.get();   // (never replaced once there)
}
}  // namespace

int arcturus_engine_cb_dispatch2(arcturus_engine_cb* cb, arcturus_engine_kernel* k, const unsigned groups[3], const unsigned threads[3],
                              arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                              arcturus_engine_texture* const* textures, unsigned textureCount,
                              arcturus_engine_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t g[3] = {groups[0], groups[1], groups[2]}, t[3] = {threads[0], threads[1], threads[2]};
    return dispatchWith(cb, k->kernel, nullptr, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                        [&](const Bindings& b) { return cb->cb->dispatch(k->kernel->kernel, g, t, b); });
}

int arcturus_engine_cb_dispatch_indirect(arcturus_engine_cb* cb, arcturus_engine_kernel* k, arcturus_engine_buffer* args, uint64_t argsOffset, const unsigned threads[3],
                                      arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                                      arcturus_engine_texture* const* textures, unsigned textureCount,
                                      arcturus_engine_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t t[3] = {threads[0], threads[1], threads[2]};
    const int r = dispatchWith(cb, k->kernel, nullptr, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                               [&](const Bindings& b) { return cb->cb->dispatchIndirect(k->kernel->kernel, *args->buffer, argsOffset, t, b); });
    if (r == 0) cb->cb->keep(args->buffer);   // the GPU reads the counts out of it as it runs
    return r;
}

int arcturus_engine_cb_dispatch_threads(arcturus_engine_cb* cb, arcturus_engine_kernel* k, const uint64_t threads[3], const uint64_t size[3],
                                     arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                                     arcturus_engine_texture* const* textures, unsigned textureCount,
                                     arcturus_engine_sampler* const* samplers, unsigned samplerCount) {
    // along each axis the whole groups, then the partial one: at most two runs of groups of one size
    struct Run { uint32_t firstGroup, groups, threads; };
    Run runs[3][2];
    uint32_t numRuns[3] = {}, inGrid[3];
    bool uneven = false;
    for (int i = 0; i < 3; i++) {
        const std::string axis(1, "xyz"[i]);
        if (threads[i] == 0 || size[i] == 0) return failed("a grid of " + std::to_string(threads[i]) + " threads in groups of " + std::to_string(size[i]) + " along " + axis), -1;
        if (threads[i] > UINT32_MAX) return failed("a grid of " + std::to_string(threads[i]) + " threads along " + axis + ": the GPU counts to " + std::to_string(UINT32_MAX)), -1;
        const uint32_t whole = uint32_t(threads[i] / size[i]), rest = uint32_t(threads[i] % size[i]);
        if (whole != 0) runs[i][numRuns[i]++] = {0, whole, uint32_t(size[i])};
        if (rest != 0) runs[i][numRuns[i]++] = {whole, 1, rest};
        inGrid[i] = whole + (rest != 0 ? 1 : 0);
        uneven |= numRuns[i] == 2 || (rest != 0 && k->kernel->asksDispatchSize);
    }
    if (!uneven) {
        const unsigned g[3] = {runs[0][0].groups, runs[1][0].groups, runs[2][0].groups}, t[3] = {runs[0][0].threads, runs[1][0].threads, runs[2][0].threads};
        return arcturus_engine_cb_dispatch2(cb, k, g, t, buffers, offsets, count, textures, textureCount, samplers, samplerCount);
    }
    if (unevenOf(k) == nullptr) return -1;
    const std::shared_ptr<CompiledKernel> kernel = k->uneven;
    syncAll(cb);
    for (uint32_t piece = 0; piece < numRuns[0] * numRuns[1] * numRuns[2]; piece++) {
        const Run* at[3] = {&runs[0][piece % numRuns[0]], &runs[1][piece / numRuns[0] % numRuns[1]], &runs[2][piece / numRuns[0] / numRuns[1]]};
        GridWords words{};
        uint32_t g[3], t[3];
        for (int i = 0; i < 3; i++) {
            g[i] = at[i]->groups, t[i] = at[i]->threads;
            words[i] = uint32_t(at[i]->firstGroup * size[i]);
            words[3 + i] = at[i]->firstGroup;
            words[6 + i] = uint32_t(threads[i]);
            words[9 + i] = inGrid[i];
            words[12 + i] = uint32_t(std::min<uint64_t>(size[i], UINT32_MAX));
        }
        if (dispatchWith(cb, kernel, &words, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                         [&](const Bindings& b) { return cb->cb->dispatch(kernel->kernel, g, t, b); }) != 0) return -1;
    }
    return 0;
}

void arcturus_engine_cb_set_threadgroup_length(arcturus_engine_cb* cb, unsigned length) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, length] { cb->threadgroupLength = length; });
    cb->threadgroupLength = length;
}

void arcturus_engine_cb_set_threadgroup_length_at(arcturus_engine_cb* cb, unsigned index, unsigned length) {
    if (index == 0) return arcturus_engine_cb_set_threadgroup_length(cb, length);
    if (index >= 8) return;
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, index, length] { cb->threadgroupLengths[index] = length; });
    cb->threadgroupLengths[index] = length;
}

int arcturus_engine_cb_append(arcturus_engine_cb* cb, arcturus_engine_cb* other) {
    syncAll(cb);
    if (!cb->cb->append(*other->cb)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    return 0;
}

void arcturus_engine_cb_set_indirect(arcturus_engine_cb* cb, arcturus_engine_buffer* args, uint64_t offset) {
    if (deferring(cb)) {
        std::shared_ptr<Buffer> b = args != nullptr ? args->buffer : nullptr;
        return cb->deferrer->post(cb->pending, [cb, b, offset] { cb->indirect = b; cb->indirectOffset = offset; });
    }
    cb->indirect = args != nullptr ? args->buffer : nullptr;
    cb->indirectOffset = offset;
}

int arcturus_engine_cb_dispatch(arcturus_engine_cb* cb, arcturus_engine_kernel* k, const unsigned groups[3], const unsigned threads[3],
                             arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
    return arcturus_engine_cb_dispatch2(cb, k, groups, threads, buffers, offsets, count, nullptr, 0, nullptr, 0);
}

// --- the render path: a program of two stages, and one draw of it -------------------------------------------------------

static arcturus_engine_program* programOf(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, unsigned colorPixelFormat) {
    std::string why;
    std::unique_ptr<CompiledProgram> p = linkProgram(std::move(vs), std::move(fs), PixelFormat(colorPixelFormat), &why);
    if (p == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new arcturus_engine_program;
    r->program = std::move(p);
    r->color = colorPixelFormat;
    return r;
}

arcturus_engine_program* arcturus_engine_program_new_bitcode(const void* vsBitcode, size_t vsSize, const void* fsBitcode, size_t fsSize, unsigned colorPixelFormat) {
    return arcturus_engine_program_new_bitcode_constants(vsBitcode, vsSize, nullptr, 0, fsBitcode, fsSize, nullptr, 0, colorPixelFormat);
}

namespace {
arcturus_engine_program* newProgram(const void* vsBitcode, size_t vsSize, const arcturus_engine_constant* vsConstants, unsigned vsCount,
                                 const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                 unsigned colorPixelFormat, unsigned samples);
}  // namespace

arcturus_engine_program* arcturus_engine_program_new_bitcode_linked(const void* vsBitcode, size_t vsSize, const arcturus_engine_constant* vsConstants, unsigned vsCount,
                                                              const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                                              const arcturus_engine_linked* linked, unsigned count, unsigned colorPixelFormat) {
    std::vector<LinkedFunction> functions;
    for (unsigned i = 0; i < count; i++) {
        if (linked[i].name == nullptr || linked[i].bitcode == nullptr) continue;
        const uint8_t* b = static_cast<const uint8_t*>(linked[i].bitcode);
        functions.push_back(LinkedFunction{linked[i].name, std::vector<uint8_t>(b, b + linked[i].size)});
    }
    LinkedScope scope(std::move(functions));
    return arcturus_engine_program_new_bitcode_samples(vsBitcode, vsSize, vsConstants, vsCount, fsBitcode, fsSize, fsConstants, fsCount, nullptr, 0,
                                                    colorPixelFormat, 1);
}

arcturus_engine_program* arcturus_engine_program_new_bitcode_samples(const void* vsBitcode, size_t vsSize, const arcturus_engine_constant* vsConstants, unsigned vsCount,
                                                               const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                                               const arcturus_engine_linked* linked, unsigned count, unsigned colorPixelFormat,
                                                               unsigned samples) {
    if (samples != 1 && samples != 2 && samples != 4) {
        failed("rasterSampleCount " + std::to_string(samples) + ": 1, 2 or 4 are served");
        return nullptr;
    }
    std::vector<LinkedFunction> functions;
    for (unsigned i = 0; i < count; i++) {
        if (linked == nullptr || linked[i].name == nullptr || linked[i].bitcode == nullptr) continue;
        const uint8_t* b = static_cast<const uint8_t*>(linked[i].bitcode);
        functions.push_back(LinkedFunction{linked[i].name, std::vector<uint8_t>(b, b + linked[i].size)});
    }
    // (an empty scope where there are none: a call of the other entry points inside one keeps that one's)
    std::optional<LinkedScope> scope;
    if (!functions.empty()) scope.emplace(std::move(functions));
    arcturus_engine_program* p = newProgram(vsBitcode, vsSize, vsConstants, vsCount, fsBitcode, fsSize, fsConstants, fsCount, colorPixelFormat, samples);
    if (p != nullptr) p->program->program.samples = samples;
    return p;
}

arcturus_engine_program* arcturus_engine_program_new_bitcode_constants(const void* vsBitcode, size_t vsSize, const arcturus_engine_constant* vsConstants, unsigned vsCount,
                                                                 const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                                                 unsigned colorPixelFormat) {
    return newProgram(vsBitcode, vsSize, vsConstants, vsCount, fsBitcode, fsSize, fsConstants, fsCount, colorPixelFormat, 1);
}

namespace {
// the two stages compiled and linked; SAMPLES the targets' count a fragment function that reads them is compiled for
arcturus_engine_program* newProgram(const void* vsBitcode, size_t vsSize, const arcturus_engine_constant* vsConstants, unsigned vsCount,
                                 const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                 unsigned colorPixelFormat, unsigned samples) {
    std::string why;
    std::unique_ptr<CompiledStage> vs = compileStage(vsBitcode, vsSize, &why, constantsOf(vsConstants, vsCount));
    if (vs == nullptr) {
        failed(why);
        return nullptr;
    }
    // no fragment bitcode: a pipeline with no fragment function (a depth-only one), which runs null_fs -- a fragment
    // function of our own that writes nothing (tests/shaders/null_fs.ll), compiled as any other so that it links
    if (fsBitcode == nullptr || fsSize == 0) {
        fsBitcode = kernels::null_fs_bc;
        fsSize = sizeof kernels::null_fs_bc;
        fsConstants = nullptr;
        fsCount = 0;
    }
    // the FS's device buffers past the VS's in the one IBO table the two share
    std::unique_ptr<CompiledStage> fs = compileStage(fsBitcode, fsSize, &why, constantsOf(fsConstants, fsCount), vs->stage.k.numSsbos, nullptr, samples);
    if (fs == nullptr) {
        failed(why);
        return nullptr;
    }
    return programOf(std::move(vs), std::move(fs), colorPixelFormat);
}
}  // namespace

arcturus_engine_program* arcturus_engine_program_specialize(arcturus_engine_program* base, const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants,
                                                     unsigned fsCount, unsigned binding, const void* bytes, size_t length) {
    return arcturus_engine_program_specialize_part(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, nullptr, length);
}

int arcturus_engine_function_control_bytes(const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants, unsigned fsCount,
                                        unsigned binding, size_t length, uint8_t* mask) {
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) {
        failed("the control bytes need the function's bitcode and room for the mask");
        return -1;
    }
    std::string why;
    std::vector<uint8_t> m;
    if (!knownBufferControlBytes(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m, &why) || m.size() != length) {
        failed(why.empty() ? std::string("no control bytes") : why);
        return -1;
    }
    memcpy(mask, m.data(), length);
    return 0;
}

namespace {
arcturus_engine_program* specializeOf(arcturus_engine_program* base, const void* fsBitcode, size_t fsSize, const arcturus_engine_constant* fsConstants,
                                   unsigned fsCount, unsigned binding, const void* bytes, const uint8_t* fold, size_t length, bool cachedOnly) {
    if (base == nullptr || fsBitcode == nullptr || fsSize == 0 || bytes == nullptr) {
        failed("a specialisation needs the program, its fragment function's bitcode and the buffer's bytes");
        return nullptr;
    }
    std::string why;
    KnownBuffer known;
    known.binding = binding;
    known.bytes.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + length);
    if (fold != nullptr) known.fold.assign(fold, fold + length);
    const Program& was = base->program->program;
    // (for the base's sample count: its fetches read the base's targets)
    std::unique_ptr<CompiledStage> fs = cachedOnly ? compileStageCached(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), was.fsIboBase, &known, was.samples)
                                                   : compileStage(fsBitcode, fsSize, &why, constantsOf(fsConstants, fsCount), was.fsIboBase, &known, was.samples);
    if (fs == nullptr) {
        if (!cachedOnly) failed(why);
        return nullptr;
    }
    std::unique_ptr<CompiledProgram> p = linkProgram(base->program->vs, std::move(fs), PixelFormat(base->color), &why);
    if (p == nullptr) {
        failed(why);
        return nullptr;
    }
    // the pipeline's own state, which the base was given after it was linked
    p->program.vertexDescriptor = was.vertexDescriptor;
    p->program.blend = was.blend;
    for (uint32_t i = 0; i + 1 < kMaxColorOutputs; i++) p->program.moreBlend[i] = was.moreBlend[i];
    p->program.samples = was.samples;
    auto* r = new arcturus_engine_program;
    r->program = std::move(p);
    r->color = base->color;
    return r;
}
}  // namespace

arcturus_engine_program* arcturus_engine_program_specialize_part(arcturus_engine_program* base, const void* fsBitcode, size_t fsSize,
                                                          const arcturus_engine_constant* fsConstants, unsigned fsCount, unsigned binding,
                                                          const void* bytes, const uint8_t* fold, size_t length) {
    return specializeOf(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, fold, length, false);
}

arcturus_engine_program* arcturus_engine_program_specialize_cached(arcturus_engine_program* base, const void* fsBitcode, size_t fsSize,
                                                            const arcturus_engine_constant* fsConstants, unsigned fsCount, unsigned binding,
                                                            const void* bytes, const uint8_t* fold, size_t length) {
    return specializeOf(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, fold, length, true);
}

const char* arcturus_engine_compiler_build(void) { return compilerBuild(); }
unsigned arcturus_engine_cache_prune(void) { return stageCachePrune(); }
unsigned arcturus_engine_cache_generation(void) { return stageCacheGen(); }

unsigned arcturus_engine_program_stage_words(arcturus_engine_program* p, unsigned stage) {
    if (p == nullptr || stage > 1) return 0;
    return (stage == 0 ? p->program->program.vs : p->program->program.fs).k.numWords;
}

// FUNCTION of LIBRARY as WANT (a vertex or a fragment function): its bitcode, or nullptr with the reason left
static bool functionBitcode(arcturus_engine_library* l, const char* function, MetalFunction::Type want, const uint8_t** bytes, uint64_t* length) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    if (f == nullptr || !l->lib.bitcode(*f, bytes, length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return false;
    }
    if (f->type != want) {
        failed(std::string(function) + " is not a " + (want == MetalFunction::kVertex ? "vertex" : "fragment") + " function (TYPE " + std::to_string(f->type) + ")");
        return false;
    }
    return true;
}

arcturus_engine_program* arcturus_engine_program_new(arcturus_engine_library* vsLibrary, const char* vs, arcturus_engine_library* fsLibrary, const char* fs,
                                               unsigned colorPixelFormat) {
    const uint8_t* vsBytes = nullptr;
    const uint8_t* fsBytes = nullptr;
    uint64_t vsLength = 0, fsLength = 0;
    if (!functionBitcode(vsLibrary, vs, MetalFunction::kVertex, &vsBytes, &vsLength) || !functionBitcode(fsLibrary, fs, MetalFunction::kFragment, &fsBytes, &fsLength)) {
        return nullptr;
    }
    return arcturus_engine_program_new_bitcode(vsBytes, size_t(vsLength), fsBytes, size_t(fsLength), colorPixelFormat);
}

void arcturus_engine_program_free(arcturus_engine_program* p) { delete p; }
const char* arcturus_engine_program_name(arcturus_engine_program* p) { return p->program->name.c_str(); }

// STAGE 0 is the vertex stage, 1 the fragment stage; another number has no resources
static const CompiledStage* stageOf(arcturus_engine_program* p, unsigned stage) {
    return stage == 0 ? p->program->vs.get() : stage == 1 ? p->program->fs.get() : nullptr;
}

unsigned arcturus_engine_program_resource_count(arcturus_engine_program* p, unsigned stage) {
    const CompiledStage* s = stageOf(p, stage);
    return s != nullptr ? unsigned(s->resources.size()) : 0;
}

int arcturus_engine_program_resource(arcturus_engine_program* p, unsigned stage, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    const CompiledStage* s = stageOf(p, stage);
    if (s == nullptr || i >= s->resources.size()) return -1;
    const Resource& r = s->resources[i];
    if (kind) *kind = unsigned(r.kind);
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

int arcturus_engine_program_set_vertex_attribute(arcturus_engine_program* p, unsigned index, unsigned format, unsigned offset, unsigned bufferIndex) {
    if (index >= kMaxVertexAttributes) {
        failed("vertex attribute " + std::to_string(index) + ": MTLVertexDescriptor's attributes are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.attributes[index] = VertexAttribute{VertexFormat(format), offset, bufferIndex};
    return 0;
}

int arcturus_engine_program_set_vertex_layout(arcturus_engine_program* p, unsigned bufferIndex, unsigned stride, unsigned stepFunction, unsigned stepRate) {
    if (bufferIndex >= kMaxVertexBuffers) {
        failed("vertex layout " + std::to_string(bufferIndex) + ": MTLVertexDescriptor's layouts are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.layouts[bufferIndex] = VertexLayout{stride, VertexStep(stepFunction), stepRate};
    return 0;
}

void arcturus_engine_program_set_blend(arcturus_engine_program* p, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb, unsigned dstRgb,
                                    unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    arcturus_engine_program_set_blend_at(p, 0, enabled, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask);
}

void arcturus_engine_program_set_alpha(arcturus_engine_program* p, int toCoverage, int toOne) {
    p->program->program.alphaToCoverage = toCoverage != 0;
    p->program->program.alphaToOne = toOne != 0;
}
void arcturus_engine_program_set_rasterizes(arcturus_engine_program* p, int rasterizes) { p->program->program.rasterizes = rasterizes != 0; }
int arcturus_engine_program_set_samples(arcturus_engine_program* p, unsigned samples) {
    if (samples != 1 && samples != 2 && samples != 4) {
        failed("rasterSampleCount " + std::to_string(samples) + ": 1, 2 or 4 are served");
        return -1;
    }
    p->program->program.samples = samples;
    return 0;
}

int arcturus_engine_program_set_blend_at(arcturus_engine_program* p, unsigned index, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb,
                                      unsigned dstRgb, unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    if (index >= kMaxColorOutputs) {
        failed("blend of colour attachment " + std::to_string(index) + ": there are 8, 0 to 7");
        return -1;
    }
    const ColorBlend b{enabled != 0, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask};
    (index == 0 ? p->program->program.blend : p->program->program.moreBlend[index - 1]) = b;
    return 0;
}

unsigned arcturus_engine_program_color_writes(arcturus_engine_program* p) {
    const Program& program = p->program->program;
    unsigned mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != a6xx::kRegidNone && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

// the C interface's pass as the core's: attachment 0, 1 to 7, the depth attachment and their actions
static RenderPass passOf(const struct arcturus_engine_render_pass* pass) {
    RenderPass rp;
    if (pass == nullptr) return rp;
    rp.color0 = pass->color0 != nullptr ? pass->color0->texture.get() : nullptr;
    rp.level = pass->color0_level;
    rp.slice = pass->color0_slice;
    rp.load = LoadAction(pass->load_action);
    rp.store = StoreAction(pass->store_action);
    for (int i = 0; i < 4; i++) rp.clearColor[i] = pass->clear_color[i];
    for (unsigned i = 0; i < kMaxColorOutputs - 1; i++) {
        const auto& m = pass->more[i];
        rp.more[i].texture = m.texture != nullptr ? m.texture->texture.get() : nullptr;
        rp.more[i].level = m.level;
        rp.more[i].slice = m.slice;
        rp.more[i].load = LoadAction(m.load_action);
        rp.more[i].store = StoreAction(m.store_action);
        for (int c = 0; c < 4; c++) rp.more[i].clearColor[c] = m.clear_color[c];
    }
    rp.depth = pass->depth != nullptr ? pass->depth->texture.get() : nullptr;
    rp.depthLevel = pass->depth_level;
    rp.depthSlice = pass->depth_slice;
    rp.depthLoad = LoadAction(pass->depth_load_action);
    rp.depthStore = StoreAction(pass->depth_store_action);
    rp.clearDepth = pass->clear_depth;
    rp.stencil = pass->stencil != nullptr ? pass->stencil->texture.get() : nullptr;
    rp.stencilLoad = LoadAction(pass->stencil_load_action);
    rp.stencilStore = StoreAction(pass->stencil_store_action);
    rp.clearStencil = pass->clear_stencil;
    rp.resolve = pass->resolve[0] != nullptr ? pass->resolve[0]->texture.get() : nullptr;
    rp.resolveLevel = pass->resolve_level[0], rp.resolveSlice = pass->resolve_slice[0];
    rp.width = pass->target_width, rp.height = pass->target_height;
    for (unsigned i = 0; i < kMaxColorOutputs - 1; i++) {
        rp.more[i].resolve = pass->resolve[i + 1] != nullptr ? pass->resolve[i + 1]->texture.get() : nullptr;
        rp.more[i].resolveLevel = pass->resolve_level[i + 1], rp.more[i].resolveSlice = pass->resolve_slice[i + 1];
    }
    return rp;
}

// the pass's texture objects, alive until the GPU is done with them, whatever the caller frees meanwhile
static void keepPassAlive(arcturus_engine_cb* cb, const struct arcturus_engine_render_pass* pass) {
    if (pass->color0 != nullptr) cb->cb->keepAlive(pass->color0->texture);
    for (const auto& m : pass->more) {
        if (m.texture != nullptr) cb->cb->keepAlive(m.texture->texture);
    }
    if (pass->depth != nullptr) cb->cb->keepAlive(pass->depth->texture);
    for (const arcturus_engine_texture* r : pass->resolve) {
        if (r != nullptr) cb->cb->keepAlive(r->texture);   // (the resolveTextures the pass writes as it ends)
    }
    if (pass->visibility != nullptr) cb->cb->keep(pass->visibility->buffer);   // the result words the draws write
}

int arcturus_engine_cb_draw(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass,
                         const struct arcturus_engine_viewport* viewport, const struct arcturus_engine_scissor* scissor, unsigned primitive,
                         unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, arcturus_engine_buffer* const* vsBuffers,
                         const uint64_t* vsOffsets, unsigned vsCount, arcturus_engine_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount) {
    return arcturus_engine_cb_draw2(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers,
                                 fsOffsets, fsCount, nullptr, 0, nullptr, 0);
}

namespace {
// the draws of the C interface in one: INDEX_BUFFER non-NULL is an indexed draw
int drawCommon(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass, const struct arcturus_engine_viewport* viewport,
               const struct arcturus_engine_scissor* scissor, unsigned primitive, unsigned vertexStart, unsigned vertexCount, unsigned instanceCount,
               arcturus_engine_buffer* indexBuffer, unsigned indexType, uint64_t indexOffset, int baseVertex, unsigned baseInstance,
               arcturus_engine_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount, arcturus_engine_buffer* const* fsBuffers,
               const uint64_t* fsOffsets, unsigned fsCount, arcturus_engine_texture* const* fsTextures, unsigned fsTextureCount,
               arcturus_engine_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    // an indirect draw's words in place of the counts (arcturus_engine_cb_set_indirect): taken first, so that this draw
    // alone has them whether it is drawn or refused
    std::shared_ptr<Buffer> indirect = std::move(cb->indirect);
    cb->indirect = nullptr;
    // the two [[buffer(n)]] tables by Metal's index (setVertexBuffer / setFragmentBuffer); render::encode reads what each
    // stage's pushed ranges name and refuses a range with nothing bound by name
    static thread_local Bindings vsb, fsb;
    static thread_local std::vector<std::shared_ptr<const void>> members;
    static thread_local std::string whyMembers;
    auto fillTable = [](Bindings& b, arcturus_engine_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
        b.buffers.resize(count);
        for (unsigned i = 0; i < count; i++) {
            b.buffers[i] = (buffers != nullptr && buffers[i] != nullptr)
                               ? Binding{buffers[i]->buffer.get(), offsets != nullptr ? offsets[i] : 0}
                               : Binding{};
        }
        b.textures.clear();
        b.samplers.clear();
        b.threadgroupBases.clear();
        b.sharedBytes = 0;
        b.threadgroupBasesUbo = 0xffffffffu;
    };
    fillTable(vsb, vsBuffers, vsOffsets, vsCount);
    // the vertex stage's textures and samplers, as arcturus_engine_cb_set_vertex_textures left them, and its own constexpr
    // samplers past them, as the fragment stage's below
    for (const auto& t : cb->vsTextures) vsb.textures.push_back(t.get());
    for (const auto& m : cb->vsSamplers) vsb.samplers.push_back(m ? &*m : nullptr);
    for (const auto& [index, sampler] : p->program->vs->inlineSamplers) {
        if (vsb.samplers.size() <= index) vsb.samplers.resize(index + 1, nullptr);
        vsb.samplers[index] = &sampler;
    }
    fillTable(fsb, fsBuffers, fsOffsets, fsCount);
    // the fragment stage's [[texture(n)]] and [[sampler(n)]] by Metal's index (setFragmentTexture / setFragmentSamplerState)
    fsb.textures.resize(fsTextureCount, nullptr);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) fsb.textures[i] = fsTextures[i]->texture.get();
    }
    fsb.samplers.resize(fsSamplerCount, nullptr);
    for (unsigned i = 0; i < fsSamplerCount; i++) {
        if (fsSamplers != nullptr && fsSamplers[i] != nullptr) fsb.samplers[i] = &fsSamplers[i]->sampler;
    }
    // the fragment function's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : p->program->fs->inlineSamplers) {
        if (fsb.samplers.size() <= index) fsb.samplers.resize(index + 1, nullptr);
        fsb.samplers[index] = &sampler;
    }
    // both stages' argument-buffer members, from what the sets hold, at the indices the front end gave them
    members.clear();
    whyMembers.clear();
    if (!bindArgumentBuffers(p->program->vs->resources, &vsb, &members, &whyMembers) ||
        !bindArgumentBuffers(p->program->fs->resources, &fsb, &members, &whyMembers)) {
        failed(whyMembers);
        cb->cb->refuse(whyMembers);
        return -1;
    }
    for (auto& m : members) cb->cb->keepAlive(std::move(m));
    const RenderPass rp = passOf(pass);
    // what MTLRenderCommandEncoder's default viewport covers: the first attachment the pass has, colour before depth
    // (a depth-only pass's is the depth texture)
    const Texture* target = rp.color0;
    uint32_t targetLevel = rp.level;
    for (unsigned i = 0; target == nullptr && i < kMaxColorOutputs - 1; i++) {
        target = rp.more[i].texture;
        targetLevel = rp.more[i].level;
    }
    if (target == nullptr) {
        target = rp.depth;
        targetLevel = rp.depthLevel;
    }
    Draw d;
    d.primitive = Primitive(primitive);
    d.vertexStart = vertexStart;
    d.vertexCount = vertexCount;
    d.instanceCount = instanceCount;
    d.indexBuffer = indexBuffer != nullptr ? indexBuffer->buffer.get() : nullptr;
    d.indexType = indexType;
    d.indexOffset = indexOffset;
    d.baseVertex = baseVertex;
    d.baseInstance = baseInstance;
    d.indirect = indirect.get();
    d.indirectOffset = cb->indirectOffset;
    // MTLRenderCommandEncoder's defaults: a viewport over the whole attachment with depth 0..1, no scissor (the whole attachment)
    if (viewport != nullptr) {
        d.viewport = Viewport{viewport->x, viewport->y, viewport->width, viewport->height, viewport->znear, viewport->zfar};
    } else {
        // (the level drawn into: a pass into mip level 1 of a 512 x 512 texture covers 256 x 256)
        d.viewport = Viewport{0, 0, target != nullptr ? double(target->level(targetLevel).width) : 1.0,
                              target != nullptr ? double(target->level(targetLevel).height) : 1.0, 0, 1};
    }
    if (scissor != nullptr) {
        d.scissor = Scissor{scissor->x, scissor->y, scissor->width, scissor->height};
    }
    if (pass != nullptr) {
        for (int i = 0; i < 4; i++) d.blendColor[i] = pass->blend_color[i];
        if (pass->depth_state_set) d.depth = DepthState{pass->depth_compare, pass->depth_write != 0};
        d.bias = DepthBias{pass->depth_bias * (pass->depth_bias_step != 0 ? pass->depth_bias_step : 1), pass->depth_bias_slope, pass->depth_bias_clamp};
        d.depthClamp = pass->depth_clamp != 0;
        d.outlined = pass->outlined != 0;
        d.cullMode = pass->cull_mode;
        d.winding = pass->winding;
        if (pass->stencil_state_set) {
            auto face = [](const arcturus_engine_render_pass::arcturus_engine_stencil_face& f) {
                return StencilFace{f.compare, f.stencil_fail, f.depth_fail, f.pass, f.read_mask, f.write_mask};
            };
            d.stencil.enabled = true;
            d.stencil.front = face(pass->stencil_front);
            d.stencil.back = face(pass->stencil_back);
            d.stencil.frontReference = pass->stencil_front_reference;
            d.stencil.backReference = pass->stencil_back_reference;
        }
        if (pass->visibility_mode != 0) {
            d.visibility = pass->visibility != nullptr ? pass->visibility->buffer.get() : nullptr;
            d.visibilityMode = pass->visibility_mode;
            d.visibilityOffset = pass->visibility_offset;
            d.visibilityReset = pass->visibility_reset != 0;
        }
    }
    if (!cb->cb->draw(p->program->program, rp, d, vsb, fsb)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    // the bound buffers live until the GPU has read them, whatever the caller frees meanwhile
    for (unsigned i = 0; i < vsCount; i++) if (vsBuffers != nullptr && vsBuffers[i] != nullptr) cb->cb->keep(vsBuffers[i]->buffer);
    for (unsigned i = 0; i < fsCount; i++) if (fsBuffers != nullptr && fsBuffers[i] != nullptr) cb->cb->keep(fsBuffers[i]->buffer);
    // the target's memory and object, and the program's words, live until the GPU is done, whatever the caller frees meanwhile
    if (target != nullptr) cb->cb->keep(target->buffer());
    keepPassAlive(cb, pass);
    cb->cb->keepAlive(p->program);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) cb->cb->keepAlive(fsTextures[i]->texture);   // the draw keeps the memory already
    }
    for (const auto& t : cb->vsTextures) {
        if (t != nullptr) cb->cb->keepAlive(t);
    }
    if (indirect != nullptr) cb->cb->keep(indirect);   // the CP reads the draw's words out of it as it runs
    return 0;
}
}  // namespace

void arcturus_engine_cb_set_vertex_textures(arcturus_engine_cb* cb, arcturus_engine_texture* const* textures, unsigned textureCount,
                                         arcturus_engine_sampler* const* samplers, unsigned samplerCount) {
    if (!deferring(cb) && textureCount == 0 && samplerCount == 0 && cb->vsTextures.empty() && cb->vsSamplers.empty()) {
        return;
    }
    if (deferring(cb)) {
        auto t = std::make_shared<Handles<arcturus_engine_texture>>();
        auto m = std::make_shared<Handles<arcturus_engine_sampler>>();
        t->take(textures, textureCount);
        m->take(samplers, samplerCount);
        return cb->deferrer->post(cb->pending, [cb, t, m, textureCount, samplerCount] {
            arcturus_engine_cb_set_vertex_textures(cb, t->get(), textureCount, m->get(), samplerCount);
        });
    }
    cb->vsTextures.assign(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures != nullptr && textures[i] != nullptr) cb->vsTextures[i] = textures[i]->texture;
    }
    cb->vsSamplers.assign(samplerCount, std::nullopt);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers != nullptr && samplers[i] != nullptr) cb->vsSamplers[i] = samplers[i]->sampler;
    }
}

namespace {
// a draw's arguments as the C interface takes them, for the recording thread: what they point at is the buffer's Named
struct PostedDraw {
    arcturus_engine_program* program;
    const arcturus_engine_render_pass* pass;
    const arcturus_engine_viewport* viewport;
    const arcturus_engine_scissor* scissor;
    arcturus_engine_buffer* const *vs, *const *fs;
    const uint64_t *vsOffsets, *fsOffsets;
    arcturus_engine_texture* const* fsTextures;
    arcturus_engine_sampler* const* fsSamplers;
    arcturus_engine_buffer* index;
    uint64_t indexOffset;
    unsigned vsCount, fsCount, fsTextureCount, fsSamplerCount;
    unsigned primitive, start, count, instances, baseInstance, indexType;
    int baseVertex;
};
PostedDraw* posted(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass,
                   const struct arcturus_engine_viewport* viewport, const struct arcturus_engine_scissor* scissor, arcturus_engine_buffer* const* vsb,
                   const uint64_t* vso, unsigned vsn, arcturus_engine_buffer* const* fsb, const uint64_t* fso, unsigned fsn,
                   arcturus_engine_texture* const* fst, unsigned fstn, arcturus_engine_sampler* const* fss, unsigned fssn) {
    if (cb->named == nullptr) cb->named = std::make_unique<Named>();
    Named& n = *cb->named;
    auto buffers = [&n](arcturus_engine_buffer* const* a, unsigned count) -> arcturus_engine_buffer* const* {
        if (a == nullptr) return nullptr;
        arcturus_engine_buffer** w = n.words<arcturus_engine_buffer*>(count);
        for (unsigned i = 0; i < count; i++) w[i] = n.buffer(a[i]);
        return w;
    };
    PostedDraw* d = n.words<PostedDraw>(1);
    *d = {};
    d->program = n.program(p);
    d->pass = n.pass(pass);
    d->viewport = n.copy(viewport, 1);
    d->scissor = n.copy(scissor, 1);
    d->vs = buffers(vsb, vsn), d->vsOffsets = n.copy(vso, vsn), d->vsCount = vsn;
    d->fs = buffers(fsb, fsn), d->fsOffsets = n.copy(fso, fsn), d->fsCount = fsn;
    d->fsTextureCount = fstn, d->fsSamplerCount = fssn;
    if (fst != nullptr) {
        arcturus_engine_texture** w = n.words<arcturus_engine_texture*>(fstn);
        for (unsigned i = 0; i < fstn; i++) w[i] = n.texture(fst[i]);
        d->fsTextures = w;
    }
    if (fss != nullptr) {
        arcturus_engine_sampler** w = n.words<arcturus_engine_sampler*>(fssn);
        for (unsigned i = 0; i < fssn; i++) w[i] = const_cast<arcturus_engine_sampler*>(n.copy(fss[i], 1));
        d->fsSamplers = w;
    }
    return d;
}
}  // namespace

int arcturus_engine_cb_draw2(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass,
                          const struct arcturus_engine_viewport* viewport, const struct arcturus_engine_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, arcturus_engine_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, arcturus_engine_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          arcturus_engine_texture* const* fsTextures, unsigned fsTextureCount, arcturus_engine_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb)) {
        PostedDraw* d = posted(cb, p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount,
                               fsSamplers, fsSamplerCount);
        d->primitive = primitive, d->start = vertexStart, d->count = vertexCount, d->instances = instanceCount;
        cb->deferrer->post(cb->pending, [cb, d] {
            refusedThere(cb, arcturus_engine_cb_draw2(cb, d->program, d->pass, d->viewport, d->scissor, d->primitive, d->start, d->count, d->instances, d->vs,
                                                   d->vsOffsets, d->vsCount, d->fs, d->fsOffsets, d->fsCount, d->fsTextures, d->fsTextureCount, d->fsSamplers,
                                                   d->fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, 0, vsBuffers, vsOffsets, vsCount,
                      fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int arcturus_engine_cb_resolve_depth(arcturus_engine_cb* cb, arcturus_engine_texture* from, arcturus_engine_texture* to, unsigned toLevel, unsigned toSlice,
                                  unsigned width, unsigned height, unsigned filter) {
    const Texture &f = *from->texture, &t = *to->texture;
    if (!f.info().depth || !t.info().depth || f.samples() == 1 || t.samples() != 1) return failed("a depth resolve is from a multisample depth texture into one of one sample"), -1;
    if (filter > 2) return failed("depth resolve filter " + std::to_string(filter) + ": Sample0, Min and Max are the ones there are"), -1;
    if (toLevel >= t.levels() || t.level(toLevel).width != f.width() || t.level(toLevel).height != f.height()) {
        return failed("a depth resolve of " + std::to_string(f.width()) + " x " + std::to_string(f.height()) + " into a level of another size"), -1;
    }
    const arcturus_engine_constant constants[2] = {{0, filter, {}}, {1, f.samples(), {}}};
    arcturus_engine_program* p = ownProgram(kernels::resolve_depth_fs_bc, sizeof kernels::resolve_depth_fs_bc, constants, 2);
    if (p == nullptr) return -1;
    arcturus_engine_render_pass pass{};
    pass.depth = to, pass.depth_level = toLevel, pass.depth_slice = toSlice, pass.depth_store_action = 1;
    pass.target_width = width, pass.target_height = height;
    pass.depth_state_set = 1, pass.depth_compare = 7, pass.depth_write = 1;
    const arcturus_engine_viewport whole{0, 0, double(f.width()), double(f.height()), 0, 1};
    return arcturus_engine_cb_draw2(cb, p, &pass, &whole, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0, &from, 1, nullptr, 0);
}

int arcturus_engine_cb_resolve_stencil(arcturus_engine_cb* cb, arcturus_engine_texture* from, arcturus_engine_texture* to, unsigned width, unsigned height,
                                    unsigned filter) {
    const Texture &f = *from->texture, &t = *to->texture;
    if (!f.info().stencil || !t.info().stencil || f.samples() == 1 || t.samples() != 1) return failed("a stencil resolve is from a multisample texture with a stencil into one of one sample"), -1;
    if (filter > 2) return failed("stencil resolve filter " + std::to_string(filter) + ": sample 0's, that of the least depth and that of the greatest are the ones there are"), -1;
    if (t.width() != f.width() || t.height() != f.height()) {
        return failed("a stencil resolve of " + std::to_string(f.width()) + " x " + std::to_string(f.height()) + " into a texture of another size"), -1;
    }
    const arcturus_engine_constant constants[2] = {{0, filter, {}}, {1, f.samples(), {}}};
    arcturus_engine_program* p = ownProgram(kernels::resolve_stencil_fs_bc, sizeof kernels::resolve_stencil_fs_bc, constants, 2);
    arcturus_engine_texture bytes;
    bytes.texture = p != nullptr ? flatStencil(from->texture) : nullptr;
    if (bytes.texture == nullptr) return -1;
    arcturus_engine_texture* const both[2] = {&bytes, from};
    const render::BlitRect all{0, 0, width != 0 ? std::min(width, f.width()) : f.width(), height != 0 ? std::min(height, f.height()) : f.height(), 0};
    return drawStencils(cb, p, to, all, {0, 0, 0, 0}, nullptr, 0, both, 2);
}

int arcturus_engine_cb_draw3(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass,
                          const struct arcturus_engine_viewport* viewport, const struct arcturus_engine_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, unsigned baseInstance, arcturus_engine_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, arcturus_engine_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          arcturus_engine_texture* const* fsTextures, unsigned fsTextureCount, arcturus_engine_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb)) {
        PostedDraw* d = posted(cb, p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount,
                               fsSamplers, fsSamplerCount);
        d->primitive = primitive, d->start = vertexStart, d->count = vertexCount, d->instances = instanceCount, d->baseInstance = baseInstance;
        cb->deferrer->post(cb->pending, [cb, d] {
            refusedThere(cb, arcturus_engine_cb_draw3(cb, d->program, d->pass, d->viewport, d->scissor, d->primitive, d->start, d->count, d->instances,
                                                   d->baseInstance, d->vs, d->vsOffsets, d->vsCount, d->fs, d->fsOffsets, d->fsCount, d->fsTextures,
                                                   d->fsTextureCount, d->fsSamplers, d->fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, baseInstance, vsBuffers, vsOffsets,
                      vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int arcturus_engine_cb_draw_indexed(arcturus_engine_cb* cb, arcturus_engine_program* p, const struct arcturus_engine_render_pass* pass,
                                 const struct arcturus_engine_viewport* viewport, const struct arcturus_engine_scissor* scissor, unsigned primitive,
                                 unsigned indexCount, unsigned indexType, arcturus_engine_buffer* indexBuffer, uint64_t indexOffset, unsigned instanceCount,
                                 int baseVertex, unsigned baseInstance, arcturus_engine_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount,
                                 arcturus_engine_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount, arcturus_engine_texture* const* fsTextures,
                                 unsigned fsTextureCount, arcturus_engine_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    if (deferring(cb) && indexBuffer == nullptr) {
        // (refused on the recording thread, in its place among the jobs: here it would write the command buffer's error
        // while that thread records into the same buffer)
        cb->deferrer->post(cb->pending, [cb] { cb->cb->refuse("an indexed draw with no index buffer"); });
        failed("an indexed draw with no index buffer");
        return -1;
    }
    if (deferring(cb)) {
        PostedDraw* d = posted(cb, p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount,
                               fsSamplers, fsSamplerCount);
        d->primitive = primitive, d->count = indexCount, d->instances = instanceCount, d->baseVertex = baseVertex, d->baseInstance = baseInstance;
        d->index = cb->named->buffer(indexBuffer), d->indexType = indexType, d->indexOffset = indexOffset;
        cb->deferrer->post(cb->pending, [cb, d] {
            refusedThere(cb, arcturus_engine_cb_draw_indexed(cb, d->program, d->pass, d->viewport, d->scissor, d->primitive, d->count, d->indexType, d->index,
                                                          d->indexOffset, d->instances, d->baseVertex, d->baseInstance, d->vs, d->vsOffsets, d->vsCount,
                                                          d->fs, d->fsOffsets, d->fsCount, d->fsTextures, d->fsTextureCount, d->fsSamplers,
                                                          d->fsSamplerCount));
        });
        return 0;
    }
    if (indexBuffer == nullptr) {
        failed("an indexed draw with no index buffer");
        cb->cb->refuse("an indexed draw with no index buffer");
        return -1;
    }
    int r = drawCommon(cb, p, pass, viewport, scissor, primitive, 0, indexCount, instanceCount, indexBuffer, indexType, indexOffset, baseVertex, baseInstance,
                       vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
    if (r == 0) cb->cb->keep(indexBuffer->buffer);   // the indices live until the GPU has read them, whatever the caller frees
    return r;
}

int arcturus_engine_cb_clear(arcturus_engine_cb* cb, const struct arcturus_engine_render_pass* pass) {
    // (no pass is posted too: a clear refused records into the buffer as one served does, on the recording thread)
    if (deferring(cb)) {
        if (cb->named == nullptr) cb->named = std::make_unique<Named>();
        const arcturus_engine_render_pass* p = cb->named->pass(pass);
        cb->deferrer->post(cb->pending, [cb, p] { refusedThere(cb, arcturus_engine_cb_clear(cb, p)); });
        return 0;
    }
    if (!cb->cb->clear(passOf(pass))) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    keepPassAlive(cb, pass);
    return 0;
}

void arcturus_engine_cb_barrier(arcturus_engine_cb* cb) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb] { cb->cb->barrier(); });
    cb->cb->barrier();
}

void arcturus_engine_cb_fail(arcturus_engine_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        return cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuse(w); });
    }
    cb->cb->refuse(why != nullptr ? why : "refused");
}

void arcturus_engine_cb_commit(arcturus_engine_cb* cb, void (*callback)(arcturus_engine_cb*, void*), void* context) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, callback, context] { arcturus_engine_cb_commit(cb, callback, context); });
    // (what the posted draws named goes with the GPU's work, not with the caller's last reference to the buffer)
    if (cb->named != nullptr) cb->cb->addCompletedHandler([cb](CommandBuffer&) { cb->named.reset(); });
    if (callback != nullptr) {
        cb->cb->addCompletedHandler([cb, callback, context](CommandBuffer&) { callback(cb, context); });
    }
    cb->cb->commit();
}

int arcturus_engine_cb_commit_ahead(arcturus_engine_cb* cb, void (*callback)(arcturus_engine_cb*, void*), void* context, const uint32_t* surfaces,
                                    unsigned count) {
    if (!deferring(cb)) {
        arcturus_engine_cb_commit(cb, callback, context);
        return 1;   // (given already)
    }
    Gpu* gpu = &cb->cb->gpu();
    std::vector<uint32_t> promised;
    while (promised.size() < count && gpu->promise(surfaces[promised.size()])) promised.push_back(surfaces[promised.size()]);
    const bool all = count != 0 && promised.size() == count;
    if (!all) {
        for (const uint32_t s : promised) gpu->promiseKept(s);
        arcturus_engine_cb_commit(cb, callback, context);
        return 0;
    }
    // (kept whether or not the commit came to a submission: one that failed draws nothing, and nothing waits for it.
    // GPU outlives the job: the device goes after its queues, and a queue's recorder is drained before it does)
    cb->deferrer->post(cb->pending, [cb, callback, context, gpu, promised] {
        arcturus_engine_cb_commit(cb, callback, context);
        for (const uint32_t s : promised) gpu->promiseKept(s);
    });
    return 1;
}

void arcturus_engine_cb_wait(arcturus_engine_cb* cb) {
    syncOne(cb);
    cb->cb->waitUntilCompleted();
}

uint32_t arcturus_engine_cb_fence(arcturus_engine_cb* cb) {
    syncOne(cb);
    return cb->cb->fenceNumber();
}

int arcturus_engine_queue_fence_passed(arcturus_engine_queue* q, uint32_t fence) {
    return q != nullptr && q->queue != nullptr && q->queue->fencePassed(fence) ? 1 : 0;
}

void arcturus_engine_cb_wait_scheduled(arcturus_engine_cb* cb) {
    syncOne(cb);   // the posted commit has run: CommandQueue::submit has handed the buffer to the kernel (or it failed)
}

enum arcturus_engine_status arcturus_engine_cb_status(arcturus_engine_cb* cb) {
    syncOne(cb);
    return static_cast<enum arcturus_engine_status>(cb->cb->status());
}

const char* arcturus_engine_cb_error(arcturus_engine_cb* cb) {
    syncOne(cb);
    return cb->cb->error().c_str();
}
int64_t arcturus_engine_cb_gpu_nanoseconds(arcturus_engine_cb* cb) {
    syncOne(cb);
    return cb->cb->gpuNanoseconds();
}

}  // extern "C"

int arcturus_engine_draw_changed(uint32_t* regs, uint32_t* counts, int n) {
    namespace d = arcturus::engine::drawstats;
    int got = 0;
    for (int k = 0; k < n; k++) {
        uint32_t best = 0, at = 0;
        for (uint32_t r = 0; r < 0x10000; r++) {
            if (d::changed[r] > best) best = d::changed[r], at = r;
        }
        if (best == 0) break;
        regs[got] = at, counts[got] = best, got++;
        d::changed[at] = 0;
    }
    for (uint32_t r = 0; r < 0x10000; r++) d::changed[r] = 0;
    return got;
}

void arcturus_engine_draw_loads(uint32_t out[256]) {
    namespace d = arcturus::engine::drawstats;
    for (int i = 0; i < 256; i++) out[i] = d::loads[i], d::loads[i] = 0;
}

uint64_t arcturus_engine_draw_static_overlap(void) { return arcturus::engine::drawstats::staticOverlap.exchange(0, std::memory_order_relaxed); }
uint64_t arcturus_engine_draw_static_mismatch(uint64_t* checked, char* first, size_t size) {
    namespace ds = arcturus::engine::drawstats;
    if (checked != nullptr) *checked = ds::staticChecked.exchange(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> l(ds::staticMismatchLock);
    if (first != nullptr && size != 0) {
        snprintf(first, size, "%s", ds::staticMismatchFirst.c_str());
    }
    ds::staticMismatchFirst.clear();
    return ds::staticMismatch.exchange(0, std::memory_order_relaxed);
}

// The processor as the engine's device: memory, IOSurfaces, the thread the work runs on and the threads that help it.
//
// SPDX-License-Identifier: MIT
//
// There is no driver to ask: a buffer is memory of this process and its "GPU address" is its own. Command buffers run one
// after another, in the order they were committed, on a thread of the device; what can be shared out (tiles, vertices,
// threadgroups) goes to the helpers (parallel).
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "arcturus-engine/cpu.hpp"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/sysctl.h>
#endif

namespace arcturus::engine::cpu {

namespace load {
std::atomic<uint32_t> jobs{0};
std::atomic<uint64_t> us{0};
std::atomic<bool> byProgram{false};
namespace {
struct Spent {
    uint64_t ns = 0, pixels = 0;
};
std::mutex gSpentLock;
std::map<std::string, Spent> gSpent;
}  // namespace
void took(const char* program, uint64_t ns, uint64_t pixels) {
    std::lock_guard<std::mutex> g(gSpentLock);
    Spent& s = gSpent[program != nullptr ? program : "?"];
    s.ns += ns, s.pixels += pixels;
}
std::string programs(uint32_t most) {
    std::map<std::string, Spent> all;
    {
        std::lock_guard<std::mutex> g(gSpentLock);
        all.swap(gSpent);
    }
    std::vector<std::pair<std::string, Spent>> list(all.begin(), all.end());
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    std::string out;
    for (size_t i = 0; i < list.size() && i < most; i++) {
        char line[400];
        const Spent& s = list[i].second;
        snprintf(line, sizeof line, "%s%s %.1f ms, %.2f Mpixel, %.0f ns a pixel", i ? "; " : "", list[i].first.c_str(), double(s.ns) / 1e6, double(s.pixels) / 1e6,
                 s.pixels != 0 ? double(s.ns) / double(s.pixels) : 0.0);
        out += line;
    }
    return out;
}
}  // namespace load

namespace {

int64_t now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

void interactive() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
}

// --- IOSurfaces ---------------------------------------------------------------------------------------------------------------

// the framework's functions, found when a surface is first asked for: a build without it (a test on Linux) has no surfaces
struct SurfaceCalls {
    void* (*lookup)(uint32_t) = nullptr;
    void (*release)(const void*) = nullptr;
    void* (*base)(void*) = nullptr;
    size_t (*size)(void*) = nullptr;
    size_t (*rowBytes)(void*) = nullptr;
    size_t (*width)(void*) = nullptr;
    size_t (*height)(void*) = nullptr;
    uint32_t (*pixelFormat)(void*) = nullptr;
    size_t (*planes)(void*) = nullptr;
    size_t (*planeRowBytes)(void*, size_t) = nullptr;
    void* (*planeBase)(void*, size_t) = nullptr;
    int (*lock)(void*, uint32_t, uint32_t*) = nullptr;
    int (*unlock)(void*, uint32_t, uint32_t*) = nullptr;
    bool found = false;
};
const SurfaceCalls& surfaceCalls() {
    static const SurfaceCalls calls = [] {
        SurfaceCalls c;
#if defined(__APPLE__)
        void* lib = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
        void* core = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
        if (lib == nullptr || core == nullptr) return c;
        bool all = true;
        auto find = [&](void* from, const char* name, auto* to) {
            void* at = dlsym(from, name);
            all = all && at != nullptr;
            *to = reinterpret_cast<std::remove_pointer_t<decltype(to)>>(at);
        };
        find(lib, "IOSurfaceLookup", &c.lookup);
        find(core, "CFRelease", &c.release);
        find(lib, "IOSurfaceGetBaseAddress", &c.base);
        find(lib, "IOSurfaceGetAllocSize", &c.size);
        find(lib, "IOSurfaceGetBytesPerRow", &c.rowBytes);
        find(lib, "IOSurfaceGetWidth", &c.width);
        find(lib, "IOSurfaceGetHeight", &c.height);
        find(lib, "IOSurfaceGetPixelFormat", &c.pixelFormat);
        find(lib, "IOSurfaceGetPlaneCount", &c.planes);
        find(lib, "IOSurfaceGetBytesPerRowOfPlane", &c.planeRowBytes);
        find(lib, "IOSurfaceGetBaseAddressOfPlane", &c.planeBase);
        find(lib, "IOSurfaceLock", &c.lock);
        find(lib, "IOSurfaceUnlock", &c.unlock);
        c.found = all;
#endif
        return c;
    }();
    return calls;
}

// --- the Transport ------------------------------------------------------------------------------------------------------------

class Processor final : public Transport {
public:
    Processor() : runner_([this] { work(); }) {}
    ~Processor() override {
        {
            std::lock_guard<std::mutex> g(lock_);
            quit_ = true;
        }
        changed_.notify_all();
        runner_.join();
        for (auto& [handle, o] : objects_) drop(o);
    }

    int call(uint32_t request, void* data, size_t size) override {
        switch (request) {
        case kGetParam: {
            if (size != sizeof(MsmParam)) return EINVAL;
            auto* p = static_cast<MsmParam*>(data);
            switch (p->param) {
            case kParamGpuId: case kParamChipId: case kParamFaults: case kParamGmemSize: case kParamGmemBase: case kParamSuspends: p->value = 0; return 0;
            case kParamPriorities: p->value = 1; return 0;
            case kParamTimestamp: p->value = uint64_t(now()); return 0;
            default: return EINVAL;
            }
        }
        case kGemNew: {
            if (size != sizeof(MsmGemNew)) return EINVAL;
            auto* n = static_cast<MsmGemNew*>(data);
            const uint64_t page = uint64_t(getpagesize()), bytes = (n->size + page - 1) / page * page;
            if (n->size == 0 || bytes < n->size) return EINVAL;
            void* at = mmap(nullptr, size_t(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (at == MAP_FAILED) return ENOMEM;
            std::lock_guard<std::mutex> g(lock_);
            n->handle = nextHandle_++;
            objects_[n->handle] = Object{at, bytes, nullptr, 0};
            return 0;
        }
        case kGemInfo: {
            if (size != sizeof(MsmGemInfo)) return EINVAL;
            auto* i = static_cast<MsmGemInfo*>(data);
            std::lock_guard<std::mutex> g(lock_);
            auto it = objects_.find(i->handle);
            if (it == objects_.end()) return ENOENT;
            i->value = uint64_t(uintptr_t(it->second.at));
            return i->info == kInfoGetOffset || i->info == kInfoGetIova ? 0 : EINVAL;
        }
        case kGemClose: {
            if (size != sizeof(DrmGemClose)) return EINVAL;
            Object gone;
            {
                std::lock_guard<std::mutex> g(lock_);
                auto it = objects_.find(static_cast<DrmGemClose*>(data)->handle);
                if (it == objects_.end()) return ENOENT;
                gone = it->second;
                if (gone.surface != nullptr) surfaces_.erase(gone.id);
                objects_.erase(it);
            }
            drop(gone);
            return 0;
        }
        case kGemCpuPrep: case kGemCpuFini: return 0;   // (one memory, one view of it)
        case kSubmitQueueNew: {
            if (size != sizeof(MsmSubmitQueue)) return EINVAL;
            std::lock_guard<std::mutex> g(lock_);
            static_cast<MsmSubmitQueue*>(data)->id = nextQueue_++;
            return 0;
        }
        case kSubmitQueueClose: return 0;
        case kWaitFence: {
            if (size != sizeof(MsmWaitFence)) return EINVAL;
            const auto* w = static_cast<const MsmWaitFence*>(data);
            const int64_t until = w->timeout.seconds * 1000000000 + w->timeout.nanoseconds;
            std::unique_lock<std::mutex> g(lock_);
            if (w->fence == 0 || int32_t(w->fence - given_) > 0) return EINVAL;
            while (int32_t(w->fence - done_) > 0) {
                const int64_t left = until - now();
                if (left <= 0) return ETIMEDOUT;
                passed_.wait_for(g, std::chrono::nanoseconds(left));
            }
            return 0;
        }
        case kDarwinSurface: return size == sizeof(DarwinSurface) ? surface(static_cast<DarwinSurface*>(data)) : EINVAL;
        default: return ENOSYS;
        }
    }

    void* map(uint32_t handle, uint64_t) override {
        std::lock_guard<std::mutex> g(lock_);
        auto it = objects_.find(handle);
        return it == objects_.end() ? nullptr : it->second.at;
    }
    void unmap(uint32_t, void*) override {}
    int64_t nowNs() override { return now(); }

    bool isProcessor() const override { return true; }
    int runJob(std::function<void()> job, const std::vector<std::pair<uint32_t, bool>>& uses, uint32_t* fence) override {
        Job j;
        j.body = std::move(job);
        {
            std::lock_guard<std::mutex> g(lock_);
            for (const auto& [handle, write] : uses) {
                auto it = objects_.find(handle);
                if (it != objects_.end() && it->second.surface != nullptr) j.surfaces.emplace_back(it->second.surface, write);
            }
            *fence = ++given_;
            jobs_.push_back(std::move(j));
        }
        changed_.notify_all();
        return 0;
    }

    void catchUp() override {
        std::unique_lock<std::mutex> g(lock_);
        passed_.wait_for(g, std::chrono::seconds(1), [this] { return given_ - done_ <= kJobsAhead; });
    }

private:
    struct Object {
        void* at = nullptr;
        uint64_t bytes = 0;
        void* surface = nullptr;   // an IOSurface's memory: the surface, held
        uint32_t id = 0;
    };
    struct Job {
        std::function<void()> body;
        std::vector<std::pair<void*, bool>> surfaces;   // locked while it runs: what makes other devices see what was written
    };

    static void drop(const Object& o) {
        if (o.surface != nullptr) surfaceCalls().release(o.surface);
        else if (o.at != nullptr) munmap(o.at, size_t(o.bytes));
    }

    int surface(DarwinSurface* r) {
        const SurfaceCalls& c = surfaceCalls();
        if (!c.found) return ENOSYS;
        void* s = c.lookup(r->surface);
        if (s == nullptr) return ENOENT;
        // (the memory is mapped by the first lock, and stays where it is)
        c.lock(s, 1, nullptr);
        uint8_t* base = static_cast<uint8_t*>(c.base(s));
        const size_t planes = c.planes(s);
        uint8_t* first = planes != 0 ? static_cast<uint8_t*>(c.planeBase(s, 0)) : base;
        c.unlock(s, 1, nullptr);
        if (base == nullptr || first == nullptr) {
            c.release(s);
            return ENOTSUP;
        }
        uint8_t* from = std::min(base, first);
        r->size = c.size(s);
        r->offset = uint32_t(first - from);
        r->rowBytes = uint32_t(planes != 0 ? c.planeRowBytes(s, 0) : c.rowBytes(s));
        r->width = uint32_t(c.width(s));
        r->height = uint32_t(c.height(s));
        r->pixelFormat = c.pixelFormat(s);
        r->planes = uint32_t(planes);
        if (r->handle == kDarwinDescribe) {
            r->handle = 0;
            c.release(s);
            return 0;
        }
        std::lock_guard<std::mutex> g(lock_);
        auto it = surfaces_.find(r->surface);
        if (it != surfaces_.end()) {
            r->handle = it->second;   // the same buffer again, as a kernel answers it
            c.release(s);
            return 0;
        }
        r->handle = nextHandle_++;
        objects_[r->handle] = Object{from, r->size, s, r->surface};
        surfaces_[r->surface] = r->handle;
        return 0;
    }

    void work() {
        interactive();
        std::unique_lock<std::mutex> g(lock_);
        for (;;) {
            changed_.wait(g, [this] { return quit_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            Job j = std::move(jobs_.front());
            jobs_.pop_front();
            g.unlock();
            for (const auto& [s, write] : j.surfaces) surfaceCalls().lock(s, write ? 0 : 1, nullptr);
            const int64_t began = now();
            j.body();
            load::us += uint64_t(now() - began) / 1000, load::jobs++;
            for (const auto& [s, write] : j.surfaces) surfaceCalls().unlock(s, write ? 0 : 1, nullptr);
            j = Job{};
            g.lock();
            done_++;
            passed_.notify_all();
        }
    }

    std::mutex lock_;
    std::condition_variable changed_, passed_;
    std::map<uint32_t, Object> objects_;
    std::map<uint32_t, uint32_t> surfaces_;   // by the surface's ID: its handle
    std::deque<Job> jobs_;
    uint32_t nextHandle_ = 1, nextQueue_ = 1;
    uint32_t given_ = 0, done_ = 0;           // fences
    bool quit_ = false;
    std::thread runner_;                      // last: it uses all of the above
};

// --- the helpers ------------------------------------------------------------------------------------------------------------------

class Helpers {
public:
    explicit Helpers(uint32_t count) {
        for (uint32_t i = 1; i < count; i++) {
            std::thread([this, i] { help(i); }).detach();   // (for the life of the process)
        }
    }
    void run(uint32_t count, uint32_t threads, const std::function<void(uint32_t, uint32_t)>& fn) {
        std::lock_guard<std::mutex> one(turn_);   // (two devices of a process take turns)
        {
            std::lock_guard<std::mutex> g(lock_);
            fn_ = &fn;
            count_ = count;
            threads_ = threads;
            next_.store(0, std::memory_order_relaxed);
            busy_ = 0;
            round_++;
        }
        changed_.notify_all();
        take(fn, count, 0);
        std::unique_lock<std::mutex> g(lock_);
        fn_ = nullptr;   // (who has not woken by now has nothing left to do)
        done_.wait(g, [this] { return busy_ == 0; });
    }

private:
    void take(const std::function<void(uint32_t, uint32_t)>& fn, uint32_t count, uint32_t worker) {
        for (uint32_t i; (i = next_.fetch_add(1, std::memory_order_relaxed)) < count;) fn(i, worker);
    }
    void help(uint32_t worker) {
        interactive();
        uint64_t seen = 0;
        std::unique_lock<std::mutex> g(lock_);
        for (;;) {
            changed_.wait(g, [&] { return round_ != seen; });
            seen = round_;
            if (fn_ == nullptr || worker >= threads_) continue;
            const std::function<void(uint32_t, uint32_t)>& fn = *fn_;
            const uint32_t count = count_;
            busy_++;
            g.unlock();
            take(fn, count, worker);
            g.lock();
            if (--busy_ == 0) done_.notify_all();
        }
    }
    std::mutex turn_, lock_;
    std::condition_variable changed_, done_;
    const std::function<void(uint32_t, uint32_t)>* fn_ = nullptr;
    uint32_t count_ = 0, busy_ = 0, threads_ = 0;
    uint64_t round_ = 0;
    std::atomic<uint32_t> next_{0};
};

}  // namespace

std::unique_ptr<Transport> openProcessor() { return std::make_unique<Processor>(); }

uint32_t workers() {
    // (ARCTURUS_ENGINE_THREADS: so many, for a measurement or a device that gets too warm)
    static const uint32_t n = [] {
        const char* e = getenv("ARCTURUS_ENGINE_THREADS");
        const uint32_t asked = e != nullptr ? uint32_t(atoi(e)) : 0;
        return std::min(std::max(asked != 0 ? asked : std::thread::hardware_concurrency(), 1u), 16u);
    }();
    return n;
}

// --- heat -------------------------------------------------------------------------------------------------------------------------

namespace {

bool kernelsThermometer(Heat* h) {
#if defined(__APPLE__)
    auto read = [](const char* name, int32_t* v) {
        size_t size = sizeof *v;
        return sysctlbyname(name, v, &size, nullptr, 0) == 0 && size == sizeof *v;
    };
    // (a board without sensors, or one whose sensors are silent, says absolute zero)
    h->known = read("hw.thermal.hottest", &h->hottest) && read("hw.thermal.trip", &h->trip) && read("hw.thermal.clear", &h->clear) &&
               read("hw.thermal.critical", &h->critical) && h->hottest > -2730;
    if (!read("hw.thermal.step", &h->step) || !read("hw.thermal.most", &h->most)) h->step = h->most = 0;
#endif
    return h->known;
}

std::atomic<bool (*)(Heat*)> gThermometer{nullptr};
std::atomic<uint32_t> gThreads{0};       // 0: nobody has looked yet
std::atomic<int64_t> gLooked{0};
std::atomic<uint32_t> gMost{0};          // 0: nobody said

// whether heat is this engine's to mind: on a phone, unless it was told how many threads to use. (A Mac minds its own)
bool minds() {
    static const bool yes = [] {
#if defined(__APPLE__) && TARGET_OS_IPHONE
        return getenv("ARCTURUS_ENGINE_THREADS") == nullptr;
#else
        return false;
#endif
    }();
    return yes;
}

}  // namespace

uint32_t threadsFor(const Heat& h, uint32_t now, uint32_t most) {
    most = std::max(most, 1u);
    now = std::min(std::max(now, 1u), most);
    // No thermometer: nobody would tell of a phone that gets hot. Half of the cores, and no more than were drawing.
    if (!h.known) return std::min(now, std::max(most / 2, 1u));
    if (h.hottest >= h.critical) return 1;
    // The kernel slows the cores itself (thermal=2), and that is enough until it has no slower to go. Giving up threads at the
    // same mark as well left the window server with one or two for as long as the phone stayed warm.
    if (h.most > 0 && h.step < h.most) return std::min(now + 1, most);
    if (h.hottest >= h.trip) return std::max(now - 1, 1u);
    if (h.hottest <= h.clear) return std::min(now + 1, most);
    return now;
}

void setThermometer(bool (*read)(Heat*)) {
    gThermometer = read;
    gThreads = 0;
}
void setMostThreads(uint32_t most) {
    gMost = most;
    gThreads = 0;
}

uint32_t threadsNow() {
    bool (*const given)(Heat*) = gThermometer;
    const uint32_t asked = gMost, most = asked != 0 ? std::min(asked, workers()) : minds() ? usualThreads(workers()) : workers();
    if (given == nullptr && !minds()) return most;
    uint32_t n = gThreads;
    const int64_t t = now();
    if (n == 0 || given != nullptr || t - gLooked >= 1000000000) {
        gLooked = t;
        Heat h;
        (given != nullptr ? given : kernelsThermometer)(&h);
        n = threadsFor(h, n == 0 ? most : n, most);
        gThreads = n;
    }
    return n;
}

bool startAllowed(const char* dir, const char* name, const char* boot, uint64_t now) {
    if (dir == nullptr || dir[0] == 0) return true;      // (nowhere to write it down)
    const std::string path = std::string(dir) + "/processor-starts-" + name;
    char was[160] = "";
    uint64_t at[kStartsMost] = {};
    uint32_t n = 0, over = 0;
    // (a link somebody left there is not followed, and a file that is not one of these is as good as none)
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return true;
    char text[512] = "";
    const ssize_t got = pread(fd, text, sizeof text - 1, 0);
    if (got > 0) {
        char* save = nullptr;
        const char* word = strtok_r(text, "\n", &save);
        snprintf(was, sizeof was, "%s", word != nullptr ? word : "");
        if (strcmp(was, boot) == 0) {
            while ((word = strtok_r(nullptr, "\n", &save)) != nullptr) {
                if (strcmp(word, "no more") == 0) over = 1;
                else if (n < kStartsMost) at[n++] = strtoull(word, nullptr, 10);
            }
        }
    }
    uint32_t near = 0;
    for (uint32_t i = 0; i < n; i++) near += at[i] <= now && now - at[i] < kStartsWithin;
    over |= near >= kStartsMost;
    std::string out = std::string(boot) + "\n";
    if (over != 0) {
        out += "no more\n";
    } else {
        for (uint32_t i = n == kStartsMost ? 1 : 0; i < n; i++) out += std::to_string(at[i]) + "\n";
        out += std::to_string(now) + "\n";
    }
    if (ftruncate(fd, 0) == 0) (void)!pwrite(fd, out.data(), out.size(), 0);
    close(fd);
    return over == 0;
}

void parallel(uint32_t count, const std::function<void(uint32_t, uint32_t)>& fn) {
    if (count == 0) return;
    const uint32_t threads = count == 1 ? 1 : threadsNow();
    if (threads == 1) {
        for (uint32_t i = 0; i < count; i++) fn(i, 0);
        return;
    }
    static Helpers* helpers = new Helpers(workers());
    helpers->run(count, threads, fn);
}

}  // namespace arcturus::engine::cpu

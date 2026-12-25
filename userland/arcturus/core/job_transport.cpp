// SPDX-License-Identifier: MIT
//
// There is no driver to ask: a buffer is memory of this process and its "GPU address" is its own.
#include "core/job_transport.hpp"

#include <errno.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

#if defined(__APPLE__)
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace arcturus::engine {

namespace {

int64_t now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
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

}  // namespace

void workIsInteractive() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
}

int64_t JobTransport::nowNs() { return now(); }

void JobTransport::stop() {
    if (!runner_.joinable()) return;
    {
        std::lock_guard<std::mutex> g(lock_);
        quit_ = true;
    }
    changed_.notify_all();
    runner_.join();
    for (auto& [handle, o] : objects_) drop(o);
    objects_.clear();
}

void* JobTransport::allocate(uint64_t bytes) {
    void* at = mmap(nullptr, size_t(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return at == MAP_FAILED ? nullptr : at;
}
void JobTransport::release(void* at, uint64_t bytes) { munmap(at, size_t(bytes)); }

int JobTransport::call(uint32_t request, void* data, size_t size) {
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
        void* at = allocate(bytes);
        if (at == nullptr) return ENOMEM;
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

void* JobTransport::map(uint32_t handle, uint64_t) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = objects_.find(handle);
    return it == objects_.end() ? nullptr : it->second.at;
}
int JobTransport::runJob(std::function<void()> job, const std::vector<std::pair<uint32_t, bool>>& uses, uint32_t* fence) {
    Job j;
    j.body = std::move(job);
    {
        std::lock_guard<std::mutex> g(lock_);
        for (const auto& [handle, write] : uses) {
            auto it = objects_.find(handle);
            if (it != objects_.end() && it->second.surface != nullptr) j.surfaces.push_back({it->second.surface, it->second.id, write});
        }
        *fence = j.number = ++given_;
        // (before the caller returns: next he has the surface shown)
        std::vector<uint32_t> written;
        for (const Use& u : j.surfaces) {
            if (u.write) written.push_back(u.id);
        }
        if (!written.empty()) j.named = surfacesDrawing(written, j.number);
        for (const uint32_t id : written) drawing_[id] += j.named;
        jobs_.push_back(std::move(j));
    }
    changed_.notify_all();
    return 0;
}

void JobTransport::catchUp() {
    std::unique_lock<std::mutex> g(lock_);
    passed_.wait_for(g, std::chrono::seconds(1), [this] { return given_ - done_ <= kJobsAhead; });
}

void JobTransport::drop(const Object& o) {
    if (o.surface != nullptr) surfaceCalls().release(o.surface);
    else if (o.at != nullptr) release(o.at, o.bytes);
}

int JobTransport::surface(DarwinSurface* r) {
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

void JobTransport::work() {
    workIsInteractive();
    std::unique_lock<std::mutex> g(lock_);
    for (;;) {
        changed_.wait(g, [this] { return quit_ || !jobs_.empty(); });
        if (jobs_.empty()) return;
        Job j = std::move(jobs_.front());
        jobs_.pop_front();
        // (a lock waits for the drawing that was named, and here that would be this device's own: 2, kIOSurfaceLockAvoidSync)
        std::vector<uint32_t> options;
        for (const Use& u : j.surfaces) {
            const auto it = drawing_.find(u.id);
            options.push_back((u.write ? 0 : 1) | (it != drawing_.end() && it->second != 0 ? 2 : 0));
        }
        g.unlock();
        for (size_t i = 0; i < options.size(); i++) surfaceCalls().lock(j.surfaces[i].surface, options[i], nullptr);
        const int64_t began = now();
        j.body();
        ran(now() - began);
        for (size_t i = 0; i < options.size(); i++) surfaceCalls().unlock(j.surfaces[i].surface, options[i], nullptr);
        if (j.named) surfacesDrawn(j.number);
        g.lock();
        for (const Use& u : j.surfaces) {
            if (j.named && u.write && --drawing_[u.id] == 0) drawing_.erase(u.id);
        }
        g.unlock();
        j = Job{};
        g.lock();
        done_++;
        passed_.notify_all();
    }
}

}  // namespace arcturus::engine

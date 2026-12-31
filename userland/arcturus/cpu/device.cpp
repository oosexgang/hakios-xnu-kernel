// The processor as the engine's device: the threads that share its work, and how many of them a warm phone lets run.
//
// SPDX-License-Identifier: MIT
//
// Command buffers run one after another on a thread of the device (core/job_transport.cpp); what can be shared out (tiles,
// vertices, threadgroups) goes to the helpers (parallel).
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

#include "core/job_transport.hpp"
#include "cpu/cpu.hpp"
#if defined(__APPLE__)
#include <TargetConditionals.h>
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
        workIsInteractive();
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

namespace {
class Processor final : public JobTransport {
public:
    ~Processor() override { stop(); }
    std::shared_ptr<engine::Recorder> newRecorder() override { return std::make_shared<Recorder>(); }

private:
    void ran(int64_t ns) override { load::us += uint64_t(ns) / 1000, load::jobs++; }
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

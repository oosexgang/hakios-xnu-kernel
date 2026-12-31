// A device that is given functions to run: its memory, IOSurfaces, and the thread the work runs on, one job after another
// in the order they were committed. What a job does is the Recorder's (newRecorder).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/gpu.hpp"

struct arcturus_engine_device;

namespace arcturus::engine {

// the C API's device over T, which takes jobs and stages compiled for the processor
arcturus_engine_device* openOver(std::unique_ptr<Transport> t);

// (the calling thread's work is what somebody waits for)
void workIsInteractive();

class JobTransport : public Transport {
public:
    JobTransport() : runner_([this] { work(); }) {}
    ~JobTransport() override { stop(); }

    int call(uint32_t request, void* data, size_t size) override;
    void* map(uint32_t handle, uint64_t size) override;
    void unmap(uint32_t, void*) override {}
    int64_t nowNs() override;
    bool takesJobs() const override { return true; }
    int runJob(std::function<void()> job, const std::vector<std::pair<uint32_t, bool>>& uses, uint32_t* fence) override;
    void catchUp() override;

protected:
    // The jobs given are done, the thread has ended and the memory is given back: first in the destructor of a class that
    // has any of what follows, or anything a job uses
    void stop();
    // whole pages of zeros; nullptr when there are none
    virtual void* allocate(uint64_t bytes);
    virtual void release(void* at, uint64_t bytes);
    // A job that writes the IOSurfaces of these IDs was given, NUMBER its fence; true: whoever shows or locks one of them waits
    // until surfacesDrawn(NUMBER)
    virtual bool surfacesDrawing(const std::vector<uint32_t>& surfaces, uint32_t number) { return (void)surfaces, (void)number, false; }
    virtual void surfacesDrawn(uint32_t number) { (void)number; }
    // a job took NS nanoseconds
    virtual void ran(int64_t ns) { (void)ns; }

private:
    struct Object {
        void* at = nullptr;
        uint64_t bytes = 0;
        void* surface = nullptr;   // an IOSurface's memory: the surface, held
        uint32_t id = 0;
    };
    struct Use {
        void* surface;
        uint32_t id;
        bool write;
    };
    struct Job {
        std::function<void()> body;
        std::vector<Use> surfaces;   // locked while it runs: what makes other devices see what was written
        uint32_t number = 0;
        bool named = false;          // surfacesDrawing() took it
    };

    void drop(const Object& o);
    int surface(DarwinSurface* r);
    void work();

    std::mutex lock_;
    std::condition_variable changed_, passed_;
    std::map<uint32_t, Object> objects_;
    std::map<uint32_t, uint32_t> surfaces_;   // by the surface's ID: its handle
    std::deque<Job> jobs_;
    std::map<uint32_t, uint32_t> drawing_;    // by the surface's ID: how many jobs that are not done were named to write it
    uint32_t nextHandle_ = 1, nextQueue_ = 1;
    uint32_t given_ = 0, done_ = 0;           // fences
    bool quit_ = false;
    std::thread runner_;                      // last: it uses all of the above
};

}  // namespace arcturus::engine

// The GPU as the kernel's driver (DarwinGPU, iokit/Kernel/BoardGPU.cpp in darwin, its interface
// userland/include/board/uapi/gpu.h) offers it: Linux's msm DRM requests (include/uapi/drm/msm_drm.h), each one a call of the
// driver's IOKit user client whose selector is the request's number and whose structure goes in and comes back as it
// is. freedreno reaches the same driver the same way, through darwin's stand-in for libdrm (compiler/mesa/darwin-drm);
// this is the Metal driver's own way there, without Mesa.
//
// What it does: buffers (GEM objects) with their GPU address and a CPU mapping, submissions of command streams, and
// waits on the fences the driver hands back. The Transport under it is the only part that knows IOKit, so that the
// rest is tested on any machine against a fake GPU (fake_gpu.hpp).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace arcturus::engine {

// --- the requests, as the kernel's driver numbers and lays them out ---------------------------------------------------

enum Request : uint32_t {
    kGemClose = 0x09,
    kGetParam = 0x40,
    kGemNew = 0x42,
    kGemInfo = 0x43,
    kGemCpuPrep = 0x44,
    kGemCpuFini = 0x45,
    kGemSubmit = 0x46,
    kWaitFence = 0x47,
    kSubmitQueueNew = 0x4a,
    kSubmitQueueClose = 0x4b,
    kDarwinPromise = 0x79,   // darwin's own (BoardGPU.cpp promise): a submission that draws into a surface is on its way
    kDarwinSurface = 0x7e,   // darwin's own (BoardGPU.cpp surfaceBuffer): an IOSurface's memory as a buffer, by the surface's ID
};

struct MsmTimespec { int64_t seconds, nanoseconds; };
struct MsmParam { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct MsmGemNew { uint64_t size; uint32_t flags, handle; };
struct MsmGemInfo { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct MsmGemCpuPrep { uint32_t handle, op; MsmTimespec timeout; };
struct MsmGemCpuFini { uint32_t handle; };
struct MsmSubmitCmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct MsmSubmitBo { uint32_t flags, handle; uint64_t presumed; };
struct MsmGemSubmit {
    uint32_t flags, fence, nr_bos, nr_cmds;
    uint64_t bos, cmds;
    int32_t fence_fd;
    uint32_t queueid;
    uint64_t in_syncobjs, out_syncobjs;
    uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct MsmWaitFence { uint32_t fence, flags; MsmTimespec timeout; uint32_t queueid; };
struct MsmSubmitQueue { uint32_t flags, prio, id; };
struct DrmGemClose { uint32_t handle, pad; };
// struct darwin_surface (uapi/board/gpu.h): SURFACE the IOSurface's ID in; HANDLE kDarwinDescribe for a description alone,
// else back the buffer (the same handle again while this client holds the surface's buffer); SIZE the buffer's bytes
// (whole pages), OFFSET where the pixels start in it, ROW_BYTES, and the surface's WIDTH, HEIGHT, PIXEL_FORMAT (a
// FourCC, 'BGRA' and so on) and PLANES
struct DarwinSurface { uint32_t surface, handle; uint64_t size; uint32_t offset, rowBytes, width, height, pixelFormat, planes; };
constexpr uint32_t kDarwinDescribe = 0xffffffffu;
// struct darwin_promise: MADE 1 a promise, back 0 where the kernel does not take it; 0 once it is kept
struct DarwinPromise { uint32_t surface, made; };

static_assert(sizeof(MsmParam) == 24 && sizeof(MsmGemNew) == 16 && sizeof(MsmGemInfo) == 24, "msm_drm.h layout");
static_assert(sizeof(MsmSubmitCmd) == 32 && sizeof(MsmSubmitBo) == 16 && sizeof(MsmGemSubmit) == 72, "msm_drm.h layout");
static_assert(sizeof(MsmWaitFence) == 32, "msm_drm.h layout");
static_assert(sizeof(DarwinSurface) == 40, "uapi/board/gpu.h layout");

// what the kernel says of an IOSurface whose memory became a buffer
struct SurfaceInfo {
    uint64_t size = 0;
    uint32_t offset = 0, rowBytes = 0, width = 0, height = 0, pixelFormat = 0, planes = 0;
};

// GET_PARAM's numbers (msm_drm.h's MSM_PARAM_*), the ones the kernel answers. GPU_ID is 0 there: the chip id says
// what the GPU is, 0x06030500 (dt qcom,chipid, an A635-family part, "Adreno 7c+ Gen 3" to Mesa) with the phone's
// speed bin in the word above it. FAULTS counts the GPU's resets after hangs (boot-arg gpu_recover=1): a submission
// that completes after the count rose was given up by a reset, not run (command.cpp uses it that way).
enum : uint32_t {
    kPipe3D = 1,
    kParamGpuId = 1,
    kParamGmemSize = 2,
    kParamChipId = 3,
    kParamMaxFreq = 4,
    kParamTimestamp = 5,
    kParamGmemBase = 6,
    kParamPriorities = 7,
    kParamPpPgtable = 8,
    kParamFaults = 9,
    kParamSuspends = 10,
    kParamHighestBankBit = 0x10,
    kParamRaytracing = 0x11,
    kParamUbwcSwizzle = 0x12,
    kParamMacrotileMode = 0x13,
    kInfoGetOffset = 0,
    kInfoGetIova = 1,
    kBoGpuReadOnly = 0x2,
    kBoWriteCombined = 0x00020000,
    kSubmitBoRead = 0x1,
    kSubmitBoWrite = 0x2,
    kSubmitCmdBuf = 1,
};

// --- under it: the one part that talks to the kernel --------------------------------------------------------------------

class Recorder;
class Texture;

class Transport {
public:
    virtual ~Transport() = default;
    // the request with its structure in and out; 0, or an errno (ENOMEM, EINVAL, ETIMEDOUT, ...)
    virtual int call(uint32_t request, void* data, size_t size) = 0;
    // the buffer's memory in this process (the driver's client memory of the type that is the handle); nullptr if not
    virtual void* map(uint32_t handle, uint64_t size) = 0;
    virtual void unmap(uint32_t handle, void* address) = 0;
    // now, in nanoseconds of the clock the driver's deadlines are in (mach_continuous_time on the phone)
    virtual int64_t nowNs() = 0;

    // A device that is given functions to run, not packets (core/job_transport.hpp). runJob() gives JOB a fence kWaitFence
    // takes; jobs run one after another in the order given. USES: the handles of the memory it reads (false) or writes
    // (true). newRecorder(): what a command buffer for it records into.
    virtual bool takesJobs() const { return false; }
    // the GPU's name where a driver of the phone's own system has it; nullptr for any other device
    virtual const char* driverName() const { return nullptr; }
    // of one that takes jobs: the lanes of a SIMD-group and the threads of a threadgroup at the most; 0: the engine's own
    virtual uint32_t lanes() const { return 0; }
    virtual uint32_t threads() const { return 0; }
    virtual std::shared_ptr<Recorder> newRecorder() { return nullptr; }
    virtual int runJob(std::function<void()> job, const std::vector<std::pair<uint32_t, bool>>& uses, uint32_t* fence) {
        (void)job, (void)uses, (void)fence;
        return ENOSYS;
    }
    // The processor is about to read the rows of a level's SLICES slices from SLICE on, or has written a part of them, for a
    // device that has textures of its own beside them. ROOT is no view
    virtual void textureRead(const Texture& root, uint32_t level, uint32_t slice, uint32_t slices) { (void)root, (void)level, (void)slice, (void)slices; }
    virtual void textureWritten(const Texture& root, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t slice, uint32_t slices) {
        (void)root, (void)level, (void)x, (void)y, (void)w, (void)h, (void)slice, (void)slices;
    }
    // Waits until no more than kJobsAhead of the jobs given are still to be done (a second at most: whoever commits may hold
    // what one of them needs). A window server commits a frame whenever it has one to show, and Metal lets 64 wait; a
    // processor that draws four a second then showed a touch 18 seconds later (POCO X5 Pro, 20.12).
    static constexpr uint32_t kJobsAhead = 2;
    virtual void catchUp() {}
};

// DarwinGPU's user client (Darwin only: adreno/iokit_transport.cpp). nullptr when there is no such service: no gpu=1,
// no firmware, QEMU, or not the phone.
std::unique_ptr<Transport> openKernelGpu(std::string* why);

// --- the GPU --------------------------------------------------------------------------------------------------------

class Gpu;

// a buffer let go and kept for a next time (Gpu::newBo, Gpu::release)
struct PooledBo {
    uint32_t handle;
    uint32_t flags;
    uint64_t size;
    uint64_t iova;
    void* cpu;
};

// One GEM object. It is the GPU's for as long as it lives; the destructor gives it back.
class Bo {
public:
    ~Bo();
    Bo(const Bo&) = delete;
    Bo& operator=(const Bo&) = delete;

    uint32_t handle() const { return handle_; }
    uint64_t size() const { return size_; }
    uint64_t gpuAddress() const { return iova_; }
    Gpu& gpu() const { return gpu_; }
    void* cpu() const { return cpu_; }      // write-combined: write it in order, read it rarely

private:
    friend class Gpu;
    Bo(Gpu& gpu, uint32_t handle, uint64_t size, uint64_t iova, void* cpu, uint32_t flags = 0)
        : gpu_(gpu), handle_(handle), size_(size), iova_(iova), cpu_(cpu), flags_(flags) {}
    Gpu& gpu_;
    uint32_t handle_;
    uint64_t size_;
    uint64_t iova_;
    void* cpu_;
    uint32_t flags_ = 0;
    bool owned_ = true;   // false: another Bo owns the handle (Gpu::disown / pooled)
    bool counted_ = false;   // in Gpu::allocatedBytes: memory this driver asked for (not an IOSurface's)
    bool poolable_ = false;  // true for Bo allocated via newBo (eligible for Gpu pool reuse)
};

struct BoUse {
    const Bo* bo;
    bool write;
};

// the surface buffers command.cpp's surfaceBuffer keeps past their last user for GPU, let go (before GPU itself goes)
void forgetSurfaceBuffers(const class Gpu* gpu);

class Gpu {
public:
    explicit Gpu(std::unique_ptr<Transport> transport) : jobs_(transport->takesJobs()), t_(std::move(transport)) {}
    // (after every CommandQueue over it is gone: QueueHold)
    ~Gpu();

    // A CommandQueue's hold on its Gpu, its first member and so the last of it let go: the destructor waits for every
    // one. A queue lives as long as its last command buffer, and the last one may go on a thread of the driver's own
    // (the queue's waiter, a deferred commit's recorder) while the owner is closing the device: that queue's pools and
    // command memory are still going back to this Gpu then, and a Gpu freed under them corrupted the heap.
    class QueueHold {
    public:
        explicit QueueHold(Gpu& gpu);
        ~QueueHold();
        QueueHold(const QueueHold&) = delete;
        QueueHold& operator=(const QueueHold&) = delete;

    private:
        Gpu& gpu_;
    };

    // what the driver says about the GPU (kParam...): 0 and *value, or an errno
    int param(uint32_t which, uint64_t* value);
    // the chip id without the speed bin above it: 0x06030500 on the phone, 0 if the driver does not say
    uint32_t chipId();
    // how many times the kernel has reset a hung GPU in this run (0 when it cannot say)
    uint64_t faults();

    void setPoolEnabled(bool on) { poolEnabled_ = on; }
    bool poolEnabled() const { return poolEnabled_; }

    // a buffer of SIZE bytes (rounded up to a page), its GPU address and its mapping; nullptr with *error set
    std::unique_ptr<Bo> newBo(uint64_t size, uint32_t flags, int* error, bool zero = true, bool* reused = nullptr);
    // the bytes of every Bo newBo made and that is still the GPU's: MTLDevice's currentAllocatedSize, which a game
    // sizes what it keeps resident by (Resident Evil 4 asks)
    uint64_t allocatedBytes() const { return allocated_.load(std::memory_order_relaxed); }
    // the memory of IOSurface SURFACE_ID as a buffer (the kernel holds the surface while the buffer lives), *INFO what
    // the kernel says of it; the mapping is the driver's view of the same pages, nullptr when it gives none. The kernel
    // answers a surface this client holds already with the same handle: the caller must keep one Bo per handle
    // (command.cpp: surfaceBuffer). nullptr with *error: ENOENT no such surface, ENOTSUP a surface around a program's
    // own memory, ENOMEM.
    std::unique_ptr<Bo> surfaceBo(uint32_t surfaceId, SurfaceInfo* info, int* error);
    // a Bo whose handle another Bo already owns (surfaceBo's second answer for a surface): its mapping undone, the
    // handle left open for the owner to close
    void disown(std::unique_ptr<Bo> bo);
    // The display told that a submission drawing into the surface is still being recorded: a swap of it waits for that
    // one. False: not taken (a surface the display has not shown, a kernel or a device without this), and the submission
    // must be given before anybody is told of the surface. Each taken is kept with promiseKept once it has been given.
    bool promise(uint32_t surfaceId);
    void promiseKept(uint32_t surfaceId);
    // the same, for a Bo a live object still holds (a surface handle taken over from a Buffer being destroyed): its
    // mapping undone and ownership dropped in place, so its ~Bo closes nothing
    void disown(Bo& bo);

    // a submission queue of its own (the driver keeps an order per queue); 0 is the default one
    int newQueue(uint32_t priority, uint32_t* id);
    void closeQueue(uint32_t id);

    // the words [offset, offset + words) of COMMANDS run by the GPU, with the buffers it reads and writes;
    // 0 and the fence, or an errno
    int submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
               uint32_t* fence);
    // ...and as several runs of COMMANDS, (offset in bytes, words) each, one after another in one submission: one
    // CP_INDIRECT_BUFFER a run in the kernel's ring, so each at most pm4::kMaxIbWords, and kMaxSubmitCmds of them
    int submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
               uint32_t* fence);
    static constexpr size_t kMaxSubmitCmds = 128;   // the kernel's GPU_SUBMIT_CMDS (iokit/Kernel/BoardGPU.cpp)

    // until the fence has passed, or TIMEOUT_NS: 0, ETIMEDOUT, or another errno
    int wait(uint32_t queue, uint32_t fence, int64_t timeoutNs);

    // until the GPU is done with the buffer (as Metal's -waitUntilCompleted needs for a buffer the CPU reads next)
    int cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs);
    void cpuFini(const Bo& bo);

    Transport& transport() { return *t_; }
    // whether the device is given its work as jobs (Transport::takesJobs), and JOB given to it
    bool takesJobs() const { return jobs_; }
    int run(std::function<void()> job, const std::vector<BoUse>& uses, uint32_t* fence);

private:
    friend class Bo;
    const bool jobs_;
    std::mutex queuesLock_;
    std::condition_variable queuesGone_;
    uint32_t queues_ = 0;   // (under queuesLock_) QueueHolds alive
    std::atomic<uint64_t> allocated_{0};
    std::mutex poolLock_;
    std::vector<PooledBo> pool_;
    uint64_t poolBytes_ = 0;
    bool poolEnabled_ = false;
    bool closing_ = false;
    void release(Bo& bo);
    void close(const PooledBo& b);
    bool emptyPool();   // every buffer kept for a next time given back to the kernel; whether there was one
    std::unique_ptr<Bo> makeBo(uint64_t bytes, uint32_t flags, int* error);
    std::unique_ptr<Transport> t_;
};

}  // namespace arcturus::engine

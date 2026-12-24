#include "arcturus-engine/gpu.hpp"
#include "arcturus-engine/pm4.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace arcturus::engine {

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error, bool zero, bool* reused) {
    *error = 0;
    if (reused != nullptr) *reused = false;
    if (size == 0 || size > UINT64_MAX - kPage) {
        *error = EINVAL;
        return nullptr;
    }
    const uint64_t want = (size + kPage - 1) & ~(kPage - 1);
    if (poolEnabled_) {
        PooledBo found{};
        bool hit = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            size_t bestIdx = pool_.size();
            const uint64_t maxAccept = want >= 65536 ? want + (want >> 2) : want;
            for (size_t i = pool_.size(); i > 0; --i) {
                const PooledBo& p = pool_[i - 1];
                if (p.flags != flags || p.size < want || p.size > maxAccept) continue;
                if (p.size == want) {
                    bestIdx = i - 1;
                    break;
                }
                if (bestIdx == pool_.size() || p.size < pool_[bestIdx].size) {
                    bestIdx = i - 1;
                }
            }
            if (bestIdx != pool_.size()) {
                found = pool_[bestIdx];
                pool_.erase(pool_.begin() + ptrdiff_t(bestIdx));
                poolBytes_ -= found.size;
                hit = true;
            }
        }
        if (hit) {
            if (zero && found.cpu != nullptr) {
                memset(found.cpu, 0, found.size);
            }
            std::unique_ptr<Bo> bo(new Bo(*this, found.handle, found.size, found.iova, found.cpu, flags));
            bo->counted_ = true;
            bo->poolable_ = true;
            allocated_ += found.size;
            if (reused != nullptr) *reused = true;
            return bo;
        }
    }
    std::unique_ptr<Bo> bo = makeBo(want, flags, error);
    // (no memory while up to 128 MB of it lie here for a next time: this is the time)
    if (bo == nullptr && emptyPool()) bo = makeBo(want, flags, error);
    return bo;
}

std::unique_ptr<Bo> Gpu::makeBo(uint64_t bytes, uint32_t flags, int* error) {
    MsmGemNew n{};
    n.size = bytes;
    n.flags = flags;
    if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = n.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    void* cpu = t_->map(n.handle, n.size);
    if (cpu == nullptr) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        *error = ENOMEM;
        return nullptr;
    }
    std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu, flags));
    bo->counted_ = true;
    bo->poolable_ = true;
    allocated_ += n.size;
    return bo;
}

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    DarwinSurface s{};
    s.surface = surfaceId;
    if ((*error = t_->call(kDarwinSurface, &s, sizeof(s))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = s.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{s.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes};
    return std::unique_ptr<Bo>(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
}

void Gpu::disown(Bo& bo) {
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
        bo.cpu_ = nullptr;
    }
    bo.owned_ = false;
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo != nullptr) disown(*bo);
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    constexpr uint64_t kMaxPoolBytes = 128ull << 20;
    constexpr uint64_t kMaxPoolEntry = 16ull << 20;
    constexpr size_t kMaxPoolCount = 256;
    if (poolEnabled_ && bo.poolable_ && bo.size_ <= kMaxPoolEntry) {
        std::vector<PooledBo> evict;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            if (!closing_) {
                pool_.push_back(PooledBo{bo.handle_, bo.flags_, bo.size_, bo.iova_, bo.cpu_});
                poolBytes_ += bo.size_;
                bo.owned_ = false;
                while ((poolBytes_ > kMaxPoolBytes || pool_.size() > kMaxPoolCount) && !pool_.empty()) {
                    evict.push_back(pool_.front());
                    poolBytes_ -= pool_.front().size;
                    pool_.erase(pool_.begin());
                }
            }
        }
        for (const PooledBo& e : evict) close(e);
        if (!bo.owned_) return;
    }
    close(PooledBo{bo.handle_, bo.flags_, bo.size_, bo.iova_, bo.cpu_});
}

void Gpu::close(const PooledBo& b) {
    if (b.cpu != nullptr) t_->unmap(b.handle, b.cpu);
    DrmGemClose c{b.handle, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

bool Gpu::emptyPool() {
    std::vector<PooledBo> kept;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        kept.swap(pool_);
        poolBytes_ = 0;
    }
    for (const PooledBo& b : kept) close(b);
    return !kept.empty();
}

Gpu::~Gpu() {
    {
        std::unique_lock<std::mutex> g(queuesLock_);
        queuesGone_.wait(g, [this] { return queues_ == 0; });
    }
    forgetSurfaceBuffers(this);
    {
        std::lock_guard<std::mutex> g(poolLock_);
        closing_ = true;
    }
    emptyPool();
}

Gpu::QueueHold::QueueHold(Gpu& gpu) : gpu_(gpu) {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    gpu_.queues_++;
}

Gpu::QueueHold::~QueueHold() {
    // (told under the lock: once it is let go the Gpu may be destroyed, and nothing of it is touched after)
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    if (--gpu_.queues_ == 0) gpu_.queuesGone_.notify_all();
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    return submit(queue, commands, std::vector<std::pair<uint32_t, uint32_t>>{{offsetBytes, words}}, uses, fence);
}

int Gpu::submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    // (each run is a CP_INDIRECT_BUFFER of its own in the kernel's ring, whose IB_SIZE holds 20 bits: a longer one would
    // run cut short, so it is refused here, as is a count the kernel would refuse)
    if (runs.empty() || runs.size() > kMaxSubmitCmds) {
        return EINVAL;
    }
    for (const auto& [offsetBytes, words] : runs) {
        if (words == 0 || words > pm4::kMaxIbWords || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
            return EINVAL;
        }
    }
    // the command buffer is the first of the buffers; the others follow it once each, read or written
    std::vector<MsmSubmitBo> bos;
    bos.reserve(uses.size() + 1);
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.gpuAddress()});
    for (const BoUse& u : uses) {
        if (u.bo == &commands) {
            continue;
        }
        bool seen = false;
        for (MsmSubmitBo& b : bos) {
            if (b.handle == u.bo->handle()) {
                b.flags |= u.write ? kSubmitBoWrite : kSubmitBoRead;
                seen = true;
                break;
            }
        }
        if (!seen) {
            bos.push_back(MsmSubmitBo{u.write ? kSubmitBoWrite : kSubmitBoRead, u.bo->handle(), u.bo->gpuAddress()});
        }
    }
    std::vector<MsmSubmitCmd> cmds(runs.size());
    for (size_t i = 0; i < runs.size(); i++) {
        cmds[i].type = kSubmitCmdBuf;
        cmds[i].submit_idx = 0;
        cmds[i].submit_offset = runs[i].first;
        cmds[i].size = runs[i].second * 4;
    }
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = uint32_t(cmds.size());
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(cmds.data()));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::run(std::function<void()> job, const std::vector<BoUse>& uses, uint32_t* fence) {
    std::vector<std::pair<uint32_t, bool>> handles;
    handles.reserve(uses.size());
    for (const BoUse& u : uses) {
        auto it = std::find_if(handles.begin(), handles.end(), [&](const std::pair<uint32_t, bool>& h) { return h.first == u.bo->handle(); });
        if (it == handles.end()) handles.emplace_back(u.bo->handle(), u.write);
        else it->second = it->second || u.write;
    }
    return t_->runJob(std::move(job), handles, fence);
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

}  // namespace arcturus::engine

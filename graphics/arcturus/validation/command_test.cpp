// The Metal model against the fake GPU, which runs the packets: what a blit leaves in memory, the order of
// completion, the states, and the refusals.
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <random>

#include "arcturus-engine/command.hpp"
#include "arcturus-engine/fake_gpu.hpp"
#include "test.hpp"

using namespace arcturus::engine;

namespace {
struct Rig {
    explicit Rig(bool async = false, uint32_t delayUs = 0, bool recovers = true) {
        auto f = std::make_unique<FakeGpu>(async, delayUs, recovers);
        fake = f.get();
        gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
    }
    ~Rig() {
        queue.reset();
    }
    FakeGpu* fake;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<CommandQueue> queue;
};

std::shared_ptr<Buffer> buffer(Rig& r, uint64_t n) {
    std::string why;
    auto b = newBuffer(*r.gpu, n, &why);
    CHECK(b != nullptr);
    return b;
}
}  // namespace

TEST(gpu_params) {
    // what the kernel answers (darwin: bsd/dev/darwin.adreno.c, darwin_gpu_parameter), written here from that source by
    // hand, so that the fake and this test are two readings of it and not one
    Rig r;
    uint64_t v = 0;
    CHECK_EQ(r.gpu->param(kParamGpuId, &v), 0);
    CHECK_EQ(v, 0ull);                                      // "GPU_ID: none, the chip ID says it"
    CHECK_EQ(r.gpu->param(kParamChipId, &v), 0);
    CHECK_EQ(uint32_t(v), 0x06030500u);                     // GPU_CHIP_ID (dt qcom,chipid) ...
    CHECK_EQ(v >> 32, FakeGpu::kSpeedBin);                  // ... "with the speed bin above it"
    CHECK_EQ(r.gpu->chipId(), 0x06030500u);
    CHECK_EQ(r.gpu->param(kParamGmemSize, &v), 0);
    CHECK_EQ(v, 512ull * 1024);
    CHECK_EQ(r.gpu->param(kParamMaxFreq, &v), 0);
    CHECK_EQ(v, 550000000ull);                              // core_khz * 1000, the default clock
    CHECK_EQ(r.gpu->param(kParamFaults, &v), 0);
    CHECK_EQ(v, 0ull);
    CHECK_EQ(r.gpu->param(kParamPriorities, &v), 0);
    CHECK_EQ(v, 1ull);
    CHECK_EQ(r.gpu->param(kParamHighestBankBit, &v), 0);
    CHECK_EQ(v, 14ull);
    CHECK_EQ(r.gpu->param(kParamUbwcSwizzle, &v), 0);
    CHECK_EQ(v, 6ull);
    CHECK_EQ(r.gpu->param(kParamMacrotileMode, &v), 0);
    CHECK_EQ(v, 1ull);
    CHECK_EQ(r.gpu->param(0x0e, &v), EINVAL);               // VA_START: "addresses are ours to give"
    CHECK_EQ(r.gpu->param(0x0f, &v), EINVAL);               // VA_SIZE
    CHECK_EQ(r.gpu->param(0x99, &v), EINVAL);
}

TEST(copy_moves_the_bytes) {
    Rig r;
    auto a = buffer(r, 1 << 20), b = buffer(r, 1 << 20);
    std::mt19937 rng(7);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (1 << 18); i++) pa[i] = rng();
    memset(b->contents(), 0, 1 << 20);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 4096, *b, 8192, 500000));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(memcmp(static_cast<uint8_t*>(b->contents()) + 8192, static_cast<uint8_t*>(a->contents()) + 4096, 500000) == 0);
    // nothing before or after the copied range was touched
    auto* pb = static_cast<uint8_t*>(b->contents());
    bool clean = true;
    for (size_t i = 0; i < 8192; i++) clean = clean && pb[i] == 0;
    for (size_t i = 8192 + 500000; i < (1 << 20); i++) clean = clean && pb[i] == 0;
    CHECK(clean);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(fill_any_length) {
    Rig r;
    auto b = buffer(r, 1 << 20);
    for (uint64_t len : {4ull, 64ull, 256ull, 260ull, 4096ull, 65540ull, 999996ull}) {
        memset(b->contents(), 0x11, 1 << 20);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->fill(*b, 16, len, 0xa5));
        cb->commit();
        cb->waitUntilCompleted();
        auto* p = static_cast<uint8_t*>(b->contents());
        bool ok = p[15] == 0x11 && p[16 + len] == 0x11;
        for (uint64_t i = 16; i < 16 + len; i++) ok = ok && p[i] == 0xa5;
        CHECK(ok);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// iOS's fillBuffer takes any range of bytes (a Mac's wants multiples of 4): every start in a word, every length around
// one and two of them, and a long one, with the bytes on either side as they were
TEST(fill_from_any_byte_to_any_other) {
    Rig r;
    auto b = buffer(r, 1 << 16);
    auto* p = static_cast<uint8_t*>(b->contents());
    uint32_t wrong = 0, refused = 0;
    for (uint64_t at = 60; at < 68; at++) {
        for (uint64_t len : {0ull, 1ull, 2ull, 3ull, 4ull, 5ull, 6ull, 7ull, 8ull, 9ull, 1023ull, 40001ull}) {
            memset(p, 0x11, 1 << 16);
            auto cb = r.queue->commandBuffer();
            refused += !cb->fill(*b, at, len, 0xa5);
            cb->commit();
            cb->waitUntilCompleted();
            for (uint64_t i = 0; i < 1 << 16; i++) wrong += p[i] != (i >= at && i < at + len ? 0xa5 : 0x11);
        }
    }
    CHECK_EQ(refused, 0u);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A command buffer of more words than one CP_INDIRECT_BUFFER counts (IB_SIZE: 20 bits, 0xfffff words): 180 000 fills
// of a word each, six words of stream apiece, some 1.08 million words. Handed over as one IB, the command processor ran
// its size modulo 2^20 (the fake faults such an IB, as the GPU would cut it); as IBs cut between packets every fill
// lands. The control: the words before the first fill's and after the last one's are left as they were.
TEST(a_command_buffer_longer_than_one_indirect_buffer_runs_whole) {
    Rig r;
    constexpr uint32_t kFills = 180000;
    auto b = buffer(r, 4ull * (kFills + 2));
    memset(b->contents(), 0x11, 4ull * (kFills + 2));
    auto cb = r.queue->commandBuffer();
    bool recorded = true;
    for (uint32_t i = 0; i < kFills; i++) recorded = cb->fill(*b, 4ull * (i + 1), 4, uint8_t(i % 251 + 1)) && recorded;
    CHECK(recorded);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    const auto* p = static_cast<const uint8_t*>(b->contents());
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kFills; i++) wrong += p[4ull * (i + 1)] != uint8_t(i % 251 + 1) || p[4ull * (i + 1) + 3] != uint8_t(i % 251 + 1);
    CHECK_EQ(wrong, 0u);
    CHECK(p[0] == 0x11 && p[3] == 0x11 && p[4ull * (kFills + 1)] == 0x11);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(copy_then_fill_in_one_buffer_keeps_order) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    memset(a->contents(), 0x5a, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x00));
    CHECK(cb->copy(*a, 0, *b, 1024, 1024));
    CHECK(cb->fill(*b, 1536, 256, 0xff));
    cb->commit();
    cb->waitUntilCompleted();
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[1023], 0x00);
    CHECK_EQ(p[1024], 0x5a);
    CHECK_EQ(p[1535], 0x5a);
    CHECK_EQ(p[1536], 0xff);
    CHECK_EQ(p[1791], 0xff);
    CHECK_EQ(p[1792], 0x5a);
    CHECK_EQ(p[2048], 0x00);
}

TEST(unaligned_copies_go_through_the_2d_engine_byte_for_byte) {
    Rig r;
    auto a = buffer(r, 65536), b = buffer(r, 65536);
    auto* pa = static_cast<uint8_t*>(a->contents());
    auto* pb = static_cast<uint8_t*>(b->contents());
    // every byte of the source its own (a period of 251, prime, so no shift of a few bytes lands on the same values)
    for (uint32_t i = 0; i < 65536; i++) pa[i] = uint8_t(i % 251 + 1);
    memset(pb, 0xee, 65536);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 1, *b, 70, 37));          // across a 64-byte line, source and destination at different offsets in it
    CHECK(cb->copy(*a, 3, *b, 1029, 20000));     // longer than one row of the engine (0x4000 texels)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK(memcmp(pb + 70, pa + 1, 37) == 0);
    CHECK(memcmp(pb + 1029, pa + 3, 20000) == 0);
    // the bytes on either side of each range are what they were
    CHECK_EQ(pb[69], 0xee);
    CHECK_EQ(pb[107], 0xee);
    CHECK_EQ(pb[1028], 0xee);
    CHECK_EQ(pb[21029], 0xee);
}

TEST(copies_and_fills_outside_a_buffer_are_refused) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->copy(*a, 0, *b, 4000, 200));  // past the end
    std::atomic<int> handled{0};
    cb->addCompletedHandler([&](CommandBuffer& c) { handled += c.status() == CommandBuffer::kError ? 1 : 100; });
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(!cb->error().empty());
    CHECK_EQ(handled.load(), 1);
    CHECK_EQ(r.fake->stats().submits, 0u);    // nothing of it reached the GPU
    auto cb2 = r.queue->commandBuffer();
    CHECK(!cb2->fill(*b, 4094, 3, 0));
    CHECK(!cb2->fill(*b, 4097, 0, 0));
    CHECK(!cb2->fill(*b, 1, UINT64_MAX, 0));
}

// ... and with setSkipRefused only that copy or fill is left out, as a draw or a dispatch is: the work beside it is done.
TEST(a_refused_copy_is_left_out_when_the_buffer_skips_refusals) {
    Rig r;
    auto a = buffer(r, 1024), b = buffer(r, 1024);
    memset(a->contents(), 0x11, 1024);
    memset(b->contents(), 0, 1024);
    auto cb = r.queue->commandBuffer();
    cb->setSkipRefused(true);
    CHECK(!cb->copy(*a, 512, *b, 0, 513));
    CHECK(cb->lastSkipped().find("a copy of 513 bytes outside a buffer") != std::string::npos);
    CHECK(!cb->fill(*b, 1024, 1, 0xff));
    CHECK(cb->lastSkipped().find("a fill of 1 bytes outside the buffer") != std::string::npos);
    CHECK(cb->copy(*a, 0, *b, 0, 512));
    CHECK(cb->fill(*b, 512, 512, 0x22));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(cb->skipped(), 2u);
    const uint8_t* p = static_cast<const uint8_t*>(b->contents());
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < 1024; i++) wrong += p[i] != (i < 512 ? 0x11 : 0x22);
    CHECK_EQ(wrong, 0u);
}

TEST(handlers_run_in_commit_order_while_the_gpu_is_behind) {
    Rig r(true, 200);
    auto b = buffer(r, 65536);
    std::vector<int> order;
    std::mutex m;
    std::vector<std::shared_ptr<CommandBuffer>> all;
    r.fake->pause();
    for (int i = 0; i < 40; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 4 * i, 4, uint8_t(i));
        cb->addCompletedHandler([&, i](CommandBuffer&) {
            std::lock_guard<std::mutex> g(m);
            order.push_back(i);
        });
        cb->commit();
        CHECK(cb->status() == CommandBuffer::kScheduled);   // committed and handed over, the GPU not done
        all.push_back(cb);
    }
    r.fake->resume();
    all.back()->waitUntilCompleted();
    // the last one done means every one before it is done, with its handler run
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(order.size(), size_t(40));
    bool inOrder = true;
    for (int i = 0; i < int(order.size()); i++) inOrder = inOrder && order[i] == i;
    CHECK(inOrder);
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[4 * 39], 39);
}

TEST(command_memory_is_used_again) {
    Rig r(true);
    auto b = buffer(r, 4096);
    for (int i = 0; i < 100; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 0, 4096, uint8_t(i));
        cb->commit();
        cb->waitUntilCompleted();
    }
    // one command stream's buffer, taken back after every completion: not a hundred of them
    CHECK(r.queue->idleCommandBuffers() <= 2);
    CHECK(r.fake->liveBuffers() <= 4);
}

TEST(buffers_are_given_back) {
    Rig r;
    {
        auto a = buffer(r, 1 << 16);
        auto b = buffer(r, 1 << 16);
        CHECK(r.fake->liveBuffers() >= 2);
    }
    CHECK_EQ(r.fake->liveBuffers(), 0u);
}

// A kernel with so many bytes to give and no more: what the pool keeps for a next time is given back before a program is
// told that there is no memory
TEST(gpu_bo_pool_is_given_back_when_memory_runs_out) {
    struct SmallMemory : Transport {
        FakeGpu inner;
        uint64_t left = 4 << 20;
        std::map<uint32_t, uint64_t> sizes;
        int call(uint32_t r, void* d, size_t s) override {
            if (r == kGemNew && static_cast<MsmGemNew*>(d)->size > left) return ENOMEM;
            const uint32_t closed = r == kGemClose ? static_cast<DrmGemClose*>(d)->handle : 0;
            const int e = inner.call(r, d, s);
            if (e == 0 && r == kGemNew) {
                auto* n = static_cast<MsmGemNew*>(d);
                left -= sizes[n->handle] = n->size;
            }
            if (e == 0 && closed != 0) left += sizes[closed], sizes.erase(closed);
            return e;
        }
        void* map(uint32_t h, uint64_t s) override { return inner.map(h, s); }
        void unmap(uint32_t h, void* a) override { inner.unmap(h, a); }
        int64_t nowNs() override { return inner.nowNs(); }
    };
    Gpu gpu(std::make_unique<SmallMemory>());
    gpu.setPoolEnabled(true);
    int e = 0;
    for (uint32_t i = 0; i < 3; i++) CHECK(gpu.newBo(1 << 20, kBoWriteCombined, &e) != nullptr);   // (each let go at once: one kept)
    std::unique_ptr<Bo> large = gpu.newBo(4 << 20, kBoWriteCombined, &e);
    CHECK(large != nullptr);
    CHECK_EQ(e, 0);
    CHECK(gpu.newBo(1 << 20, kBoWriteCombined, &e) == nullptr);   // (nothing kept, nothing left)
    CHECK_EQ(e, ENOMEM);
    CHECK(gpu.newBo(UINT64_MAX - 5, kBoWriteCombined, &e) == nullptr);
    CHECK_EQ(e, EINVAL);
}

TEST(gpu_bo_pool_reuses_zeros_and_cleans_up) {
    struct SharedFakeTransport : Transport {
        std::shared_ptr<FakeGpu> inner = std::make_shared<FakeGpu>();
        int call(uint32_t r, void* d, size_t s) override { return inner->call(r, d, s); }
        void* map(uint32_t h, uint64_t s) override { return inner->map(h, s); }
        void unmap(uint32_t h, void* a) override { inner->unmap(h, a); }
        int64_t nowNs() override { return inner->nowNs(); }
    };
    auto t = std::make_unique<SharedFakeTransport>();
    std::shared_ptr<FakeGpu> fake = t->inner;
    {
        Gpu gpu(std::move(t));
        gpu.setPoolEnabled(true);
        std::string why;
        uint32_t handle1 = 0;
        {
            auto b1 = newBuffer(gpu, 32768, &why, true);
            CHECK(b1 != nullptr);
            handle1 = b1->bo().handle();
            std::memset(b1->contents(), 0xab, 32768);
        }
        // Bo is held in pool (1 live buffer on fake) and allocatedBytes dropped to 0
        CHECK_EQ(gpu.allocatedBytes(), 0ull);
        CHECK_EQ(fake->liveBuffers(), 1u);
        {
            bool reused = false;
            int err = 0;
            auto bo2 = gpu.newBo(32768, kBoWriteCombined, &err, true, &reused);
            CHECK(bo2 != nullptr && reused);
            CHECK_EQ(bo2->handle(), handle1);
            const auto* p = static_cast<const uint8_t*>(bo2->cpu());
            CHECK_EQ(p[0], 0);
            CHECK_EQ(p[32767], 0);
        }
        {
            // Unzeroed buffer preserves tail padding zeroing when requested via newBuffer(..., false)
            auto b3 = newBuffer(gpu, 32000, &why, false);
            CHECK(b3 != nullptr);
            CHECK_EQ(b3->bo().handle(), handle1);
            const auto* p = static_cast<const uint8_t*>(b3->contents());
            CHECK_EQ(p[32000], 0);
            CHECK_EQ(p[32063], 0);
        }
    }
    // Destruction of Gpu drains the pool and frees all kernel buffers
    CHECK_EQ(fake->liveBuffers(), 0u);
}

TEST(a_bad_stream_is_a_hang_the_kernel_resets_the_gpu_for) {
    // a packet the real GPU hangs on, with the kernel's gpu_recover=1: the hung submission's own wait fails, FAULTS
    // counts the reset, and the GPU takes work again
    Rig r;
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // parity broken
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.fake->stats().faults, 1u);
    CHECK_EQ(r.gpu->faults(), 1ull);
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(a_command_buffer_behind_a_hang_is_given_up_not_run) {
    // The reset gives up everything the GPU had been given: the fence word is set to the last submission's number, so
    // a command buffer behind the hung one completes without having run. It must say so, not claim completion over
    // memory it never touched (two zero buffers were once counted as a match that way).
    Rig r(true);
    auto b = buffer(r, 4096);
    memset(b->contents(), 0, 4096);
    r.fake->pause();
    int e = 0;
    auto bad = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bad->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bad, 0, 1, {}, &fence), 0);   // first in the ring: hangs
    auto cb = r.queue->commandBuffer();                        // behind it
    CHECK(cb->fill(*b, 0, 4096, 0xee));
    cb->commit();
    r.fake->resume();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("given up") != std::string::npos);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[0], 0);     // and indeed nothing of it ran
    CHECK_EQ(r.gpu->faults(), 1ull);
    // committed after the reset: runs
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->fill(*b, 0, 4096, 0xee));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[4095], 0xee);
}

TEST(without_recovery_the_first_hang_ends_every_later_wait) {
    // the kernel without gpu_recover=1: gGPUReported is set by the first wait that times out and never cleared
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 0ull);                           // no reset to count
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);     // still taken, as the ring takes them ...
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);    // ... and never run
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("without gpu_recover=1") != std::string::npos);
}

TEST(a_hang_with_no_reset_quarantines_the_command_buffers_memory) {
    // Without gpu_recover=1 a wait times out with the GPU neither finishing the work nor reset: it may still be reading
    // the command buffer's command BO, slabs and stamps. They must not go back to a pool for the next buffer to overwrite
    // -- the queue holds the whole command buffer in quarantine instead.
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bo->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // a packet the GPU hangs on
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);   // wedged, no reset
    CHECK_EQ(r.gpu->faults(), 0ull);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(0));
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(1));   // its memory held, not pooled
}

TEST(a_fence_never_handed_out_is_a_hang) {
    // the kernel does not know such a fence: it waits the whole patience, and that is a hang like any other
    Rig r;
    CHECK_EQ(r.gpu->wait(0, 7, 1000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(big_copies_are_cut_into_packets_the_gpu_takes) {
    Rig r;
    auto a = buffer(r, 16 << 20), b = buffer(r, 16 << 20);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (4u << 20); i++) pa[i] = uint32_t(i * 2654435761u);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 0, *b, 0, 16 << 20));
    CHECK(cb->fill(*a, 0, 16 << 20, 0x77));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint32_t*>(b->contents())[(4u << 20) - 1], uint32_t(((4u << 20) - 1) * 2654435761u));
    CHECK_EQ(static_cast<uint8_t*>(a->contents())[(16 << 20) - 1], 0x77);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

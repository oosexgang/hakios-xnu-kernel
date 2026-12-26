// The C interface the plug-in uses, on the fake GPU.
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "arcturus-engine/arcturus_engine.h"
#include "core/layout.hpp"
#include "test.hpp"

// a pass of one colour attachment, all else as Metal has it when nobody says otherwise
struct arcturus_engine_render_pass passInto(arcturus_engine_texture* color, unsigned load, unsigned store, const std::array<double, 4>& clear,
                                            const std::array<float, 4>& blend) {
    struct arcturus_engine_render_pass pass = {};
    pass.color0 = color;
    pass.load_action = load;
    pass.store_action = store;
    for (int i = 0; i < 4; i++) pass.clear_color[i] = clear[size_t(i)], pass.blend_color[i] = blend[size_t(i)];
    pass.clear_depth = 1;
    pass.depth_compare = 7;
    return pass;
}

namespace {
void counted(arcturus_engine_cb* cb, void* context) {
    if (arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED) {
        static_cast<std::atomic<int>*>(context)->fetch_add(1);
    }
}
}  // namespace

TEST(c_api_copy_and_callbacks) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    CHECK(d != nullptr);
    CHECK_EQ(arcturus_engine_gpu_id(d), 0x06030500ull);
    arcturus_engine_buffer* a = arcturus_engine_buffer_new(d, 4096);
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    CHECK_EQ(arcturus_engine_buffer_length(a), 4096ull);
    CHECK(arcturus_engine_buffer_gpu_address(a) != arcturus_engine_buffer_gpu_address(b));
    memset(arcturus_engine_buffer_contents(a), 0x3c, 4096);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    std::atomic<int> done{0};
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_copy(cb, a, 0, b, 0, 4096), 0);
    // the caller lets go of the source before the GPU has run: the command buffer keeps it
    arcturus_engine_buffer_free(a);
    arcturus_engine_cb_commit(cb, counted, &done);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    CHECK_EQ(done.load(), 1);
    CHECK_EQ(static_cast<uint8_t*>(arcturus_engine_buffer_contents(b))[4095], 0x3c);
    arcturus_engine_cb_free(cb);

    arcturus_engine_cb* bad = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_fill(bad, b, 4095, 4, 0), -1);
    CHECK(strstr(arcturus_engine_error(), "outside the buffer") != nullptr);
    arcturus_engine_cb_commit(bad, nullptr, nullptr);
    arcturus_engine_cb_wait(bad);
    CHECK(arcturus_engine_cb_status(bad) == ARCTURUS_ENGINE_ERROR);
    arcturus_engine_cb_free(bad);

    // freed while in flight: waited for, not left dangling
    for (int i = 0; i < 20; i++) {
        arcturus_engine_cb* c = arcturus_engine_cb_new(q);
        arcturus_engine_cb_fill(c, b, 0, 4096, uint8_t(i));
        arcturus_engine_cb_commit(c, counted, &done);
        arcturus_engine_cb_free(c);
    }
    CHECK_EQ(done.load(), 21);
    arcturus_engine_buffer_free(b);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
    CHECK(arcturus_engine_open() == nullptr);      // no kernel GPU on this machine
    CHECK(arcturus_engine_chip_known(0x06030500));  // this phone's
    CHECK(arcturus_engine_chip_known(0));           // a kernel that does not say
    CHECK(!arcturus_engine_chip_known(0x06060000)); // another Adreno: the tables here would hang it
    CHECK(strlen(arcturus_engine_error()) > 0);
}

namespace {
void freeItself(arcturus_engine_cb* cb, void* context) {
    arcturus_engine_cb_free(cb);   // the last reference, let go inside its own callback
    static_cast<std::atomic<int>*>(context)->fetch_add(1);
}
}  // namespace

TEST(c_api_free_inside_its_callback) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    std::atomic<int> done{0};
    for (int i = 0; i < 50; i++) {
        arcturus_engine_cb* c = arcturus_engine_cb_new(q);
        arcturus_engine_cb_fill(c, b, 0, 64, uint8_t(i));
        arcturus_engine_cb_commit(c, freeItself, &done);   // not freed here: the callback does it
    }
    arcturus_engine_cb* last = arcturus_engine_cb_new(q);
    arcturus_engine_cb_commit(last, nullptr, nullptr);
    arcturus_engine_cb_wait(last);   // in commit order: every one before it is done, with its callback
    arcturus_engine_cb_free(last);
    CHECK_EQ(done.load(), 50);
    arcturus_engine_queue_free(q);
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

TEST(c_api_a_deferred_buffer_freed_in_its_callback_is_safe) {
    // With deferred recording the commit runs on the Deferrer's worker thread. A refused buffer finishes in error there
    // and its completion handler frees the command buffer, on that same worker. The job counter must outlive the freed
    // buffer (it is shared), and freeing the buffer must not join the worker thread to itself. Run under ASAN this
    // catches the use-after-free; without the fix the worker read the freed buffer's counter.
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_queue_set_deferred(q, 1);
    std::atomic<int> done{0};
    for (int i = 0; i < 20; i++) {
        arcturus_engine_cb* c = arcturus_engine_cb_new(q);
        arcturus_engine_cb_fail(c, "a buffer not in the GPU's memory");   // finishes in error when the commit runs
        arcturus_engine_cb_commit(c, freeItself, &done);                  // deferred: the callback frees c on the worker
    }
    arcturus_engine_cb* last = arcturus_engine_cb_new(q);
    arcturus_engine_cb_commit(last, nullptr, nullptr);
    arcturus_engine_cb_wait(last);
    arcturus_engine_cb_free(last);
    CHECK_EQ(done.load(), 20);
    arcturus_engine_queue_set_deferred(q, 0);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

namespace {
// what the plug-in's command buffer does in its completion: it releases itself, and with it the last reference to
// its queue (the MTLCommandQueue an application dropped while the buffer was in flight)
struct LastHolder {
    arcturus_engine_queue* q;
    std::atomic<int> done{0};
};
void freeItselfAndItsQueue(arcturus_engine_cb* cb, void* context) {
    auto* h = static_cast<LastHolder*>(context);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(h->q);
    h->done.store(1);
}
// until the queue's memory is all given back, which its destructor does on a thread of the driver's (closing the
// device waits for that destructor to be through: Gpu::QueueHold)
bool settles(arcturus_engine_device* d, uint64_t before) {
    for (int i = 0; i < 5000; i++) {
        if (arcturus_engine_device_allocated_bytes(d) == before) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}
}  // namespace

TEST(c_api_the_last_reference_to_a_queue_may_go_in_a_completion) {
    // The completion runs on the queue's own waiting thread; the queue destroyed there joined that thread to itself
    // (std::terminate). The queue now lives as long as its command buffers, and one let go of on its own thread is
    // left to end there.
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    const uint64_t before = arcturus_engine_device_allocated_bytes(d);
    LastHolder h;
    h.q = arcturus_engine_queue_new(d);
    arcturus_engine_cb* c = arcturus_engine_cb_new(h.q);
    CHECK_EQ(arcturus_engine_cb_fill(c, b, 0, 4096, 0x5a), 0);
    arcturus_engine_cb_commit(c, freeItselfAndItsQueue, &h);
    for (int i = 0; i < 5000 && h.done.load() == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(h.done.load(), 1);
    CHECK(settles(d, before));
    CHECK_EQ(static_cast<uint8_t*>(arcturus_engine_buffer_contents(b))[4095], 0x5a);
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

TEST(c_api_the_last_reference_to_a_queue_may_go_in_a_deferred_refusal) {
    // With deferred recording a refused commit finishes on the Deferrer's worker, and its handler there frees the
    // command buffer and the queue; finish() then gave the buffer's slabs back to the freed queue (a use after free
    // under make asan). The unaligned copy is what takes a slab: a pass of the 2D engine with a table of its own.
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    const uint64_t before = arcturus_engine_device_allocated_bytes(d);
    LastHolder h;
    h.q = arcturus_engine_queue_new(d);
    arcturus_engine_queue_set_deferred(h.q, 1);
    arcturus_engine_cb* c = arcturus_engine_cb_new(h.q);
    CHECK_EQ(arcturus_engine_cb_copy(c, b, 0, b, 2048, 6), 0);
    arcturus_engine_cb_fail(c, "a buffer not in the GPU's memory");
    arcturus_engine_cb_commit(c, freeItselfAndItsQueue, &h);
    for (int i = 0; i < 5000 && h.done.load() == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(h.done.load(), 1);
    CHECK(settles(d, before));
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

// A texture over a buffer at the caller's offset and pitch, both 64-bit: the end of its last row wrapped round past 2^64
// to a small number inside the buffer, and the texture was made over memory that is not the buffer's. Twins: the same
// texture at an offset and a pitch that fit is made, and one at the largest pitch the descriptor holds is refused only
// for the rows past the buffer, not for the pitch.
TEST(c_api_a_texture_over_a_buffer_refuses_rows_that_wrap_round) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    CHECK(arcturus_engine_texture_new_buffer(b, 2, 70, 16, 1, 1, UINT64_MAX - 63, 64) == nullptr);
    CHECK(arcturus_engine_texture_new_buffer(b, 2, 70, 16, 3, 1, 0, 1ull << 63) == nullptr);
    CHECK(arcturus_engine_texture_new_buffer(b, 2, 70, 16, 1, 1, 1ull << 32, 64) == nullptr);   // (past it without wrapping)
    arcturus_engine_texture* fits = arcturus_engine_texture_new_buffer(b, 2, 70, 16, 3, 1, 1024, 64);
    CHECK(fits != nullptr);
    if (fits != nullptr) arcturus_engine_texture_free(fits);
    arcturus_engine_buffer* big = arcturus_engine_buffer_new(d, 16u << 20);
    // a pitch of 4 MiB is past the descriptor's 22 bits (it read as 0); 4 MiB less 64 is the largest it holds
    CHECK(arcturus_engine_texture_new_buffer(big, 2, 70, 16, 2, 1, 0, 4u << 20) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "at most") != nullptr);
    arcturus_engine_texture* widest = arcturus_engine_texture_new_buffer(big, 2, 70, 16, 2, 1, 0, (4u << 20) - 64);
    CHECK(widest != nullptr);
    if (widest != nullptr) arcturus_engine_texture_free(widest);
    arcturus_engine_buffer_free(big);
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

// What a copy out of a buffer's memory by the processor reads, against the buffer (the plug-in's buffer-to-texture
// copies take the offset and the strides from their caller): exactly the bytes the write reads fit at the end of the
// buffer, one more does not, and sums that pass 2^64 are refused, not wrapped round.
TEST(c_api_a_buffer_holds_the_region_a_copy_reads_or_says_not) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    arcturus_engine_texture* t = arcturus_engine_texture_new_levels(d, 2, 70, 16, 16, 1, 1);
    CHECK(t != nullptr);
    if (t != nullptr) {
        // 16 rows of 64 bytes, 128 apart: 15 * 128 + 64 = 1984 bytes
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 0, t, 16, 16, 0, 128, 0), 0);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 4096 - 1984, t, 16, 16, 0, 128, 0), 0);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 4096 - 1984 + 1, t, 16, 16, 0, 128, 0), -1);
        CHECK(strstr(arcturus_engine_error(), "reads past the buffer") != nullptr);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, UINT64_MAX - 63, t, 16, 1, 0, 64, 0), -1);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 0, t, 16, 3, 0, 1ull << 63, 0), -1);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 4096, t, 0, 0, 0, 64, 0), 0);   // (nothing read: nothing past it)
        arcturus_engine_texture_free(t);
    }
    // D images: 4 of 16 rows of 64 bytes, 1024 apart, fill the buffer exactly
    arcturus_engine_texture* v = arcturus_engine_texture_new_3d(d, 70, 16, 16, 4, 1);
    CHECK(v != nullptr);
    if (v != nullptr) {
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 0, v, 16, 16, 4, 64, 1024), 0);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 64, v, 16, 16, 4, 64, 1024), -1);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 0, v, 16, 16, 2, 64, UINT64_MAX), -1);
        arcturus_engine_texture_free(v);
    }
    // a block format reads rows of blocks (ETC2: 4 rows of 4 blocks of 8 bytes), PVRTC its whole level's blocks
    arcturus_engine_texture* e = arcturus_engine_texture_new_levels(d, 2, 180, 16, 16, 1, 1);
    CHECK(e != nullptr);
    if (e != nullptr) {
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 4096 - 128, e, 16, 16, 0, 32, 0), 0);
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 4096 - 127, e, 16, 16, 0, 32, 0), -1);
        arcturus_engine_texture_free(e);
    }
    arcturus_engine_texture* p = arcturus_engine_texture_new_levels(d, 2, 166, 64, 64, 1, 1);
    CHECK(p != nullptr);
    if (p != nullptr) {
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 2048, p, 64, 64, 0, 0, 0), 0);      // 16 x 16 blocks of 8 bytes
        CHECK_EQ(arcturus_engine_buffer_holds_region(b, 2049, p, 64, 64, 0, 0, 0), -1);
        arcturus_engine_texture_free(p);
    }
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

// With deferred recording an indexed draw with no index buffer and a clear with no pass were refused on the caller's
// thread, into the command buffer the recording thread was recording the jobs before them into (a race under make
// tsan), and ahead of those jobs: the buffer's error was the later refusal's. Posted, they come in their order.
TEST(c_api_deferred_refusals_of_a_missing_argument_keep_their_order) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_queue_set_deferred(q, 1);
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
    struct arcturus_engine_render_pass green = passInto(rt, 2, 1, {0.0, 1.0, 0.0, 0.0}, {0, 0, 0, 0});
    for (int round = 0; round < 4; round++) {
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        for (int i = 0; i < 16; i++) CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        arcturus_engine_cb_fail(cb, "the refusal before them");
        CHECK_EQ(arcturus_engine_cb_draw_indexed(cb, nullptr, &green, nullptr, nullptr, 3, 3, 0, nullptr, 0, 1, 0, 0, nullptr, nullptr, 0, nullptr,
                                              nullptr, 0, nullptr, 0, nullptr, 0),
                 -1);
        CHECK(strstr(arcturus_engine_error(), "no index buffer") != nullptr);
        arcturus_engine_cb_clear(cb, nullptr);
        for (int i = 0; i < 4; i++) CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_ERROR);
        CHECK(strcmp(arcturus_engine_cb_error(cb), "the refusal before them") == 0);
        arcturus_engine_cb_free(cb);
    }
    arcturus_engine_queue_set_deferred(q, 0);
    arcturus_engine_texture_free(rt);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// With deferred recording the draws of a pass share one copy of it, told by its words. A texture freed after a clear was
// posted leaves its handle's address to the next one made: the words are the same then, and the texture is another.
TEST(c_api_a_deferred_pass_of_the_same_words_may_be_another_texture) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_queue_set_deferred(q, 1);
    int sameAddress = 0;
    for (int round = 0; round < 16; round++) {
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        arcturus_engine_texture* first = arcturus_engine_texture_new(d, 2, 70, 16, 16, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
        struct arcturus_engine_render_pass green = passInto(first, 2, 1, {0.0, 1.0, 0.0, 0.0}, {0, 0, 0, 0});
        const void* was = first;
        CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        arcturus_engine_texture_free(first);
        arcturus_engine_texture* second = arcturus_engine_texture_new(d, 2, 70, 16, 16, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
        std::vector<uint32_t> rows(16 * 16, 0x12345678u);
        CHECK_EQ(arcturus_engine_texture_replace(second, 0, 0, 16, 16, rows.data(), 64), 0);
        sameAddress += second == was;
        green.color0 = second;
        CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        CHECK_EQ(arcturus_engine_texture_read(second, 0, 0, 16, 16, rows.data(), 64), 0);
        CHECK_EQ(rows[0], 0x0000ff00u);
        CHECK_EQ(rows[255], 0x0000ff00u);
        arcturus_engine_cb_free(cb);
        arcturus_engine_texture_free(second);
    }
    std::printf("     (%d of 16 at the address of the one before)\n", sameAddress);
    arcturus_engine_queue_set_deferred(q, 0);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

namespace {
// what one queue's recording thread does to a command buffer of another queue, whose own thread is held up meanwhile
struct TwoQueues {
    arcturus_engine_cb* other;
    std::atomic<int> held{0}, go{0}, done{0};
};
void waitForGo(arcturus_engine_cb* cb, void* context) {
    auto* t = static_cast<TwoQueues*>(context);
    t->held = 1;
    for (int i = 0; i < 5000 && t->go.load() == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    arcturus_engine_cb_free(cb);
}
void failTheOther(arcturus_engine_cb* cb, void* context) {
    auto* t = static_cast<TwoQueues*>(context);
    arcturus_engine_cb_fail(t->other, "said on the other queue's thread");
    t->done = 1;
    arcturus_engine_cb_free(cb);
}
}  // namespace

// The window server's frame, committed with its recording still going on: the display told of it instead of the caller waiting
// (arcturus_engine_cb_commit_ahead). The kernel takes four such promises at a time: thirty frames go only if each is kept. A
// surface the kernel knows nothing of: committed all the same, and the caller told to wait.
TEST(c_api_a_frame_for_the_display_is_promised_and_kept) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_texture* t =
        arcturus_engine_texture_new_iosurface(d, ARCTURUS_ENGINE_FAKE_SURFACE, 0, 80, 16, 16, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    CHECK(t != nullptr);
    const uint32_t shown[2] = {ARCTURUS_ENGINE_FAKE_SURFACE, 1234};
    arcturus_engine_queue_set_deferred(q, 1);
    for (int round = 0; round < 33; round++) {
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        struct arcturus_engine_render_pass green = passInto(t, 2, 1, {0.0, 1.0, 0.0, 1.0}, {0, 0, 0, 0});
        CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        // (the last three: with a surface that is not there, and none at all)
        CHECK_EQ(arcturus_engine_cb_commit_ahead(cb, nullptr, nullptr, shown, round < 30 ? 1 : round < 32 ? 2 : 0), round < 30 ? 1 : 0);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        arcturus_engine_cb_free(cb);
    }
    arcturus_engine_texture_free(t);
    arcturus_engine_queue_set_deferred(q, 0);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// Each queue that records deferred has a thread of its own. A handler run on one of them, that records into another queue's
// command buffer, is a caller like any: its work is posted there, behind what was posted before it.
TEST(c_api_one_queues_thread_records_nothing_for_another) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue *a = arcturus_engine_queue_new(d), *b = arcturus_engine_queue_new(d);
    arcturus_engine_queue_set_deferred(a, 1);
    arcturus_engine_queue_set_deferred(b, 1);
    TwoQueues t;
    arcturus_engine_cb *holds = arcturus_engine_cb_new(b), *says = arcturus_engine_cb_new(a);
    t.other = arcturus_engine_cb_new(b);
    arcturus_engine_cb_fail(holds, "refused");      // (one refused ends on the recording thread, and its handler runs there)
    arcturus_engine_cb_commit(holds, waitForGo, &t);
    for (int i = 0; i < 5000 && t.held.load() == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    arcturus_engine_cb_fail(t.other, "said first");
    arcturus_engine_cb_fail(says, "refused");
    arcturus_engine_cb_commit(says, failTheOther, &t);
    for (int i = 0; i < 5000 && t.done.load() == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    t.go = 1;
    CHECK_EQ(t.done.load(), 1);
    CHECK(strcmp(arcturus_engine_cb_error(t.other), "said first") == 0);
    arcturus_engine_cb_free(t.other);
    arcturus_engine_queue_free(a);
    arcturus_engine_queue_free(b);
    arcturus_engine_close(d);
}

namespace {
// the last owner of the queue let go inside a command buffer's completion, as the plug-in does when an application
// released its MTLCommandQueue with a buffer still in flight (-[ArcturusCommandBuffer dealloc] releasing the queue
// in hm_completed, on the queue's own waiting thread): MercuryPosterExtension's std::terminate, the queue's destructor
// joining the thread it ran on, in a tree without the queue's lifetime tied to its buffers
struct LastOwner {
    arcturus_engine_queue* q;
    std::atomic<int> done{0};
};
void freeQueueToo(arcturus_engine_cb* cb, void* context) {
    auto* o = static_cast<LastOwner*>(context);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(o->q);
    o->done.fetch_add(1);
}
}  // namespace

TEST(c_api_a_queue_freed_inside_its_last_buffers_callback) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 4096);
    for (int round = 0; round < 20; round++) {
        LastOwner o;
        o.q = arcturus_engine_queue_new(d);
        arcturus_engine_cb* c = arcturus_engine_cb_new(o.q);
        arcturus_engine_cb_fill(c, b, 0, 64, uint8_t(round));
        arcturus_engine_cb_commit(c, freeQueueToo, &o);
        for (int spin = 0; spin < 2000 && o.done.load() == 0; spin++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK_EQ(o.done.load(), 1);
    }
    // (the queues are let go on threads of their own: give them the time to finish before the device closes)
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    arcturus_engine_buffer_free(b);
    arcturus_engine_close(d);
}

TEST(c_api_fail_ends_in_error) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_cb* c = arcturus_engine_cb_new(q);
    arcturus_engine_cb_fail(c, "a buffer not in the GPU's memory");
    arcturus_engine_cb_commit(c, nullptr, nullptr);
    arcturus_engine_cb_wait(c);
    CHECK(arcturus_engine_cb_status(c) == ARCTURUS_ENGINE_ERROR);
    CHECK(strstr(arcturus_engine_cb_error(c), "not in the GPU") != nullptr);
    arcturus_engine_cb_free(c);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// --- libraries, compiled kernels and dispatch through the C interface -------------------------------------------

namespace {
std::vector<uint8_t> readFile(const char* path) {
    std::vector<uint8_t> bytes;
    FILE* f = fopen(path, "rb");
    if (f == nullptr) return bytes;
    uint8_t buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, f)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
    fclose(f);
    return bytes;
}
}  // namespace

TEST(c_api_library_and_kernel) {
    // a library that does not hold together is refused with the reason
    uint8_t garbage[64] = {'M', 'T', 'L', 'B', 1, 0, 2, 0};
    CHECK(arcturus_engine_library_open(garbage, sizeof garbage) == nullptr);
    CHECK(arcturus_engine_error()[0] != '\0');
    // a kernel from bitcode: a refusal by name without the compiler, fill_id with it
    std::vector<uint8_t> bc = readFile("out/host/kernels/fill_id.bc");
    if (!arcturus_engine_has_compiler()) {
        CHECK(arcturus_engine_kernel_compile_bitcode(garbage, sizeof garbage) == nullptr);
        CHECK(strstr(arcturus_engine_error(), "MESA_BUILD") != nullptr);
        std::printf("       (no compiler in this build: the C interface's compile and dispatch did not run)\n");
        return;
    }
    CHECK(!bc.empty());
    arcturus_engine_kernel* k = arcturus_engine_kernel_compile_bitcode(bc.data(), bc.size());
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        return;
    }
    CHECK(strcmp(arcturus_engine_kernel_name(k), "fill_id") == 0);
    CHECK_EQ(arcturus_engine_kernel_resource_count(k), 2u);
    unsigned kind = 99, index = 99, size = 99;
    CHECK_EQ(arcturus_engine_kernel_resource(k, 0, &kind, &index, &size), 0);
    CHECK_EQ(kind, unsigned(ARCTURUS_ENGINE_RESOURCE_DEVICE_BUFFER));
    CHECK_EQ(index, 0u);
    CHECK_EQ(arcturus_engine_kernel_resource(k, 1, &kind, &index, &size), 0);
    CHECK_EQ(kind, unsigned(ARCTURUS_ENGINE_RESOURCE_CONSTANT_BUFFER));
    CHECK_EQ(index, 1u);
    CHECK_EQ(size, 4u);
    CHECK_EQ(arcturus_engine_kernel_resource(k, 2, nullptr, nullptr, nullptr), -1);
    unsigned tg[3] = {7, 7, 7};
    arcturus_engine_kernel_threadgroup_size(k, tg);
    CHECK_EQ(tg[0], 0u);   // the dispatch's to choose
    CHECK_EQ(arcturus_engine_kernel_execution_width(k), 64u);
    CHECK_EQ(arcturus_engine_kernel_max_threads(k), 1024u);
    // dispatched on the fake GPU: well formed, and the kernel outlives the handle while in flight
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_buffer* out = arcturus_engine_buffer_new(d, 4096);
    arcturus_engine_buffer* c = arcturus_engine_buffer_new(d, 64);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    const unsigned groups[3] = {16, 1, 1}, threads[3] = {64, 1, 1};
    arcturus_engine_buffer* one[1] = {out};
    CHECK_EQ(arcturus_engine_cb_dispatch(cb, k, groups, threads, one, nullptr, 1), -1);   // the constant buffer at 1 is missing
    CHECK(strstr(arcturus_engine_error(), "no buffer bound at index 1") != nullptr);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    arcturus_engine_buffer* both[2] = {out, c};
    uint64_t offsets[2] = {0, 0};
    CHECK_EQ(arcturus_engine_cb_dispatch(cb, k, groups, threads, both, offsets, 2), 0);
    arcturus_engine_kernel_free(k);   // the command buffer keeps what the dispatch needs
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    CHECK(arcturus_engine_cb_error(cb)[0] == 0);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(q);
    arcturus_engine_buffer_free(out);
    arcturus_engine_buffer_free(c);
    arcturus_engine_close(d);
}

// --- textures and samplers through C -------------------------------------------------------------------------------------

TEST(c_api_texture_replace_and_read_convert_the_stride) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    // a 100 x 7 RGBA8Unorm (70), read and write: the GPU's rows are 512 bytes
    arcturus_engine_texture* t = arcturus_engine_texture_new(d, 2, 70, 100, 7, 3);
    CHECK(t != nullptr);
    if (t == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_close(d);
        return;
    }
    CHECK_EQ(arcturus_engine_texture_width(t), 100u);
    CHECK_EQ(arcturus_engine_texture_height(t), 7u);
    CHECK_EQ(arcturus_engine_texture_format(t), 70u);
    CHECK_EQ(arcturus_engine_texture_type(t), 2u);
    CHECK_EQ(arcturus_engine_texture_usage(t), 3u);
    CHECK_EQ(arcturus_engine_texture_bytes_per_row(t), 512ull);
    CHECK_EQ(arcturus_engine_texture_bytes_per_pixel(t), 4u);   // not the pitch over the width: 512 / 100 is 5
    unsigned bw = 0, bh = 0, bb = 0;
    CHECK_EQ(arcturus_engine_format_block(212, &bw, &bh, &bb), 1);   // ASTC_8x8_LDR: 8 x 8 texels in 16 bytes
    CHECK(bw == 8 && bh == 8 && bb == 16);
    CHECK_EQ(arcturus_engine_format_block(70, &bw, &bh, &bb), 1);    // RGBA8Unorm: one texel in 4
    CHECK(bw == 1 && bh == 1 && bb == 4);
    CHECK_EQ(arcturus_engine_format_block(3, &bw, &bh, &bb), 0);
    arcturus_engine_texture* r8 = arcturus_engine_texture_new(d, 2, 10, 3, 2, 1);   // R8Unorm, 3 wide: a 64-byte row
    CHECK(r8 != nullptr);
    if (r8 != nullptr) {
        CHECK_EQ(arcturus_engine_texture_bytes_per_pixel(r8), 1u);
        arcturus_engine_texture_free(r8);
    }
    CHECK(arcturus_engine_texture_gpu_address(t) != 0);
    CHECK_EQ(arcturus_engine_texture_gpu_address(t) % 64, 0ull);
    CHECK(arcturus_engine_texture_contents(t) != nullptr);
    // rows 480 bytes apart in, 416 apart out, 400 bytes of pixels each: what went in comes out
    std::vector<uint8_t> in(480 * 7), out(416 * 7, 0);
    for (size_t i = 0; i < in.size(); i++) in[i] = uint8_t(i * 7 + 3);
    CHECK_EQ(arcturus_engine_texture_replace(t, 0, 0, 100, 7, in.data(), 480), 0);
    CHECK_EQ(static_cast<const uint8_t*>(arcturus_engine_texture_contents(t))[512 * 4 + 17], in[480 * 4 + 17]);
    CHECK_EQ(arcturus_engine_texture_read(t, 0, 0, 100, 7, out.data(), 416), 0);
    bool same = true;
    for (int y = 0; y < 7; y++) same = same && memcmp(&out[416 * y], &in[480 * y], 400) == 0;
    CHECK(same);
    // the refusals, with their reasons
    CHECK_EQ(arcturus_engine_texture_replace(t, 96, 0, 5, 1, in.data(), 480), -1);
    CHECK(strstr(arcturus_engine_error(), "region 5 x 1 at (96, 0) lies outside the 100 x 7 texture") != nullptr);
    CHECK_EQ(arcturus_engine_texture_read(t, 0, 0, 100, 7, out.data(), 399), -1);
    CHECK(strstr(arcturus_engine_error(), "bytesPerRow 399 is shorter than a row of 100 pixels (400 bytes)") != nullptr);
    arcturus_engine_texture_free(t);
    CHECK(arcturus_engine_texture_new(d, 6, 70, 4, 4, 1) == nullptr);   // a cube array of one face
    CHECK(strstr(arcturus_engine_error(), "a cube array of 4 x 4 with 1 faces: square faces, 6 a cube") != nullptr);
    CHECK(arcturus_engine_texture_new(d, 8, 70, 4, 4, 1) == nullptr);   // past MTLTextureType
    CHECK(strstr(arcturus_engine_error(), "MTLTextureType is 0 to 7") != nullptr);
    CHECK(arcturus_engine_texture_new(d, 2, 93, 4, 4, 1) == nullptr);   // RGB9E5Float
    CHECK(strstr(arcturus_engine_error(), "pixel format 93: not one of the formats served") != nullptr);
    CHECK(arcturus_engine_texture_new(d, 2, 70, 0, 4, 1) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "each side is 1 to 32767") != nullptr);
    // the sampler: Metal's defaults encode to Gallium's words; a mode not served is NULL with the reason
    struct arcturus_engine_sampler_desc sd = {};
    sd.normalized_coordinates = 1;
    sd.lod_max_clamp = 3.4028235e38f;
    sd.max_anisotropy = 1;
    arcturus_engine_sampler* s = arcturus_engine_sampler_new(d, &sd);
    CHECK(s != nullptr);
    if (s != nullptr) {
        const uint32_t* w = arcturus_engine_sampler_words(s);
        CHECK_EQ(w[0], 0x920u);
        CHECK_EQ(w[1], 0x000fff40u);
        CHECK_EQ(w[2], 0u);
        CHECK_EQ(w[3], 0u);
        arcturus_engine_sampler_free(s);
    }
    sd.min_filter = sd.mag_filter = 1;
    sd.normalized_coordinates = 0;
    s = arcturus_engine_sampler_new(d, &sd);
    CHECK(s != nullptr);
    if (s != nullptr) {
        CHECK_EQ(arcturus_engine_sampler_words(s)[0], 0x92au);
        CHECK_EQ(arcturus_engine_sampler_words(s)[1], 0x000fff60u);
        CHECK_EQ(arcturus_engine_sampler_words(s)[2], 0x20u);
        arcturus_engine_sampler_free(s);
    }
    sd.max_anisotropy = 17;
    CHECK(arcturus_engine_sampler_new(d, &sd) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "sampler anisotropy 17: MTLSamplerDescriptor.maxAnisotropy is 1 to 16") != nullptr);
    sd.max_anisotropy = 1;
    sd.compare_function = 9;
    CHECK(arcturus_engine_sampler_new(d, &sd) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "sampler compare function 9: MTLCompareFunction is 0 to 7") != nullptr);
    arcturus_engine_close(d);
}

TEST(c_api_texture_dispatch) {
    std::vector<uint8_t> bc = readFile("out/host/kernels/tex_copy.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's texture dispatch did not run)\n");
        return;
    }
    CHECK(!bc.empty());
    arcturus_engine_kernel* k = arcturus_engine_kernel_compile_bitcode(bc.data(), bc.size());
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        return;
    }
    // tex_copy's resources: in, a texture at 1 read as uint; out, an image at 0 written as uint; both 2D
    CHECK_EQ(arcturus_engine_kernel_resource_count(k), 2u);
    unsigned kind = 99, index = 99, type = 99, element = 99, access = 99;
    CHECK_EQ(arcturus_engine_kernel_resource(k, 0, &kind, &index, nullptr), 0);
    CHECK_EQ(kind, unsigned(ARCTURUS_ENGINE_RESOURCE_TEXTURE));
    CHECK_EQ(index, 1u);
    CHECK_EQ(arcturus_engine_kernel_resource_texture(k, 0, &type, &element, &access), 0);
    CHECK_EQ(type, 2u);
    CHECK_EQ(element, 1u);
    CHECK_EQ(access, 1u);
    CHECK_EQ(arcturus_engine_kernel_resource(k, 1, &kind, &index, nullptr), 0);
    CHECK_EQ(kind, unsigned(ARCTURUS_ENGINE_RESOURCE_IMAGE));
    CHECK_EQ(index, 0u);
    CHECK_EQ(arcturus_engine_kernel_resource_texture(k, 1, &type, &element, &access), 0);
    CHECK_EQ(type, 2u);
    CHECK_EQ(element, 1u);
    CHECK_EQ(access, 2u);
    CHECK_EQ(arcturus_engine_kernel_resource_texture(k, 2, &type, &element, &access), -1);
    // ... and -1 for a buffer: fill_id's two resources
    std::vector<uint8_t> fill = readFile("out/host/kernels/fill_id.bc");
    arcturus_engine_kernel* fk = arcturus_engine_kernel_compile_bitcode(fill.data(), fill.size());
    CHECK(fk != nullptr);
    if (fk != nullptr) {
        CHECK_EQ(arcturus_engine_kernel_resource_texture(fk, 0, &type, &element, &access), -1);
        CHECK_EQ(arcturus_engine_kernel_resource_texture(fk, 1, &type, &element, &access), -1);
        arcturus_engine_kernel_free(fk);
    }
    // the dispatch: two 64 x 32 R32Uint (53) textures, out at index 0 (write), in at index 1 (read)
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_texture* out = arcturus_engine_texture_new(d, 2, 53, 64, 32, 2);
    arcturus_engine_texture* in = arcturus_engine_texture_new(d, 2, 53, 64, 32, 1);
    CHECK(out != nullptr && in != nullptr);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    const unsigned groups[3] = {8, 4, 1}, threads[3] = {8, 8, 1};
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    arcturus_engine_texture* one[1] = {out};
    CHECK_EQ(arcturus_engine_cb_dispatch2(cb, k, groups, threads, nullptr, nullptr, 0, one, 1, nullptr, 0), -1);
    CHECK(strstr(arcturus_engine_error(), "tex_copy: no texture bound at index 1") != nullptr);
    arcturus_engine_cb_free(cb);   // a command buffer keeps its first error: a fresh one for each refusal
    cb = arcturus_engine_cb_new(q);
    arcturus_engine_texture* two[2] = {out, nullptr};
    CHECK_EQ(arcturus_engine_cb_dispatch2(cb, k, groups, threads, nullptr, nullptr, 0, two, 2, nullptr, 0), -1);
    CHECK(strstr(arcturus_engine_error(), "tex_copy: no texture bound at index 1") != nullptr);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    arcturus_engine_texture* swapped[2] = {in, out};   // in has no write usage, and the kernel writes index 0
    CHECK_EQ(arcturus_engine_cb_dispatch2(cb, k, groups, threads, nullptr, nullptr, 0, swapped, 2, nullptr, 0), -1);
    CHECK(strstr(arcturus_engine_error(), "texture 0 was made without shader-write usage; tex_copy writes it") != nullptr);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    arcturus_engine_texture* both[2] = {out, in};
    CHECK_EQ(arcturus_engine_cb_dispatch2(cb, k, groups, threads, nullptr, nullptr, 0, both, 2, nullptr, 0), 0);
    arcturus_engine_texture_free(in);    // the command buffer keeps the textures' memory
    arcturus_engine_kernel_free(k);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    CHECK(arcturus_engine_cb_error(cb)[0] == 0);
    arcturus_engine_cb_free(cb);
    arcturus_engine_texture_free(out);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// --- programs and draws through C ------------------------------------------------------------------------------------------

TEST(c_api_program_and_draw) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    // a render target through C: usage bit 4 (ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET) alone and with read; a bit above it refused
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
    CHECK(rt != nullptr);
    CHECK_EQ(arcturus_engine_texture_usage(rt), 5u);
    arcturus_engine_texture* rtOnly = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    CHECK(rtOnly != nullptr);
    arcturus_engine_texture_free(rtOnly);
    CHECK(arcturus_engine_texture_new(d, 2, 70, 64, 64, 8) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "texture usage 8 has bits other than shader read (1), shader write (2) and render target (4)") != nullptr);
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_flat_vs.bc"), fsBc = readFile("out/host/kernels/tri_flat_fs.bc");
    uint8_t garbage[64] = {'B', 'C', 0xc0, 0xde};
    if (!arcturus_engine_has_compiler()) {
        // without the compiler, a program is a refusal by name, whatever the bytes
        CHECK(arcturus_engine_program_new_bitcode(garbage, sizeof garbage, garbage, sizeof garbage, 70) == nullptr);
        CHECK(strstr(arcturus_engine_error(), "no compiler in this build") != nullptr);
        std::printf("       (no compiler in this build: the C interface's program and draw did not run)\n");
        arcturus_engine_texture_free(rt);
        arcturus_engine_close(d);
        return;
    }
    CHECK(!vsBc.empty() && !fsBc.empty());
    // the program: tri_flat's two stages linked for RGBA8Unorm (70); its name and its empty resource tables
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(p != nullptr);
    if (p == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_texture_free(rt);
        arcturus_engine_close(d);
        return;
    }
    CHECK(strcmp(arcturus_engine_program_name(p), "tri_flat_vs+tri_flat_fs") == 0);
    CHECK_EQ(arcturus_engine_program_resource_count(p, 0), 0u);
    CHECK_EQ(arcturus_engine_program_resource_count(p, 1), 0u);
    CHECK_EQ(arcturus_engine_program_resource_count(p, 2), 0u);
    CHECK_EQ(arcturus_engine_program_resource(p, 0, 0, nullptr, nullptr, nullptr), -1);
    CHECK_EQ(arcturus_engine_program_resource(p, 7, 0, nullptr, nullptr, nullptr), -1);
    // the refusals of a program: the wrong format class, a kernel where a stage is wanted, garbage
    CHECK(arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 53) == nullptr);   // R32Uint
    CHECK(strcmp(arcturus_engine_error(), "the fragment stage tri_flat_fs returns floats into R32Uint, which holds integers") == 0);
    std::vector<uint8_t> kernel = readFile("out/host/kernels/fill_id.bc");
    CHECK(arcturus_engine_program_new_bitcode(kernel.data(), kernel.size(), fsBc.data(), fsBc.size(), 70) == nullptr);
    CHECK(strcmp(arcturus_engine_error(), "fill_id is a kernel: use compileAir") == 0);
    CHECK(arcturus_engine_program_new_bitcode(fsBc.data(), fsBc.size(), vsBc.data(), vsBc.size(), 70) == nullptr);   // swapped
    CHECK(strcmp(arcturus_engine_error(), "tri_flat_fs is not a vertex stage") == 0);
    CHECK(arcturus_engine_program_new_bitcode(garbage, sizeof garbage, fsBc.data(), fsBc.size(), 70) == nullptr);
    CHECK(arcturus_engine_error()[0] != '\0');
    // one draw: the whole target (NULL viewport and scissor), triangles (3), vertices 0..3, one instance, no buffers
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = passInto(rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_program_free(p);   // the command buffer keeps what the draw needs
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    CHECK(arcturus_engine_cb_error(cb)[0] == 0);
    arcturus_engine_cb_free(cb);
    // and with a viewport and a scissor given, the second triangle, a strip
    p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(p != nullptr);
    struct arcturus_engine_viewport vp = {0, 0, 32, 64, 0, 1};
    struct arcturus_engine_scissor sc = {0, 0, 32, 64};
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, &vp, &sc, 4, 3, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    // a Clear through C: with a draw (the pass's first) and without one; the fake carries the fill out, so the bytes are
    // the colour where a canary was. And the refusal of a pass without a draw that does not clear
    {
        uint8_t* bytes = static_cast<uint8_t*>(arcturus_engine_texture_contents(rt));
        const uint64_t pitch = arcturus_engine_texture_bytes_per_row(rt);
        auto everywhere = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            for (uint32_t y = 0; y < 64; y++)
                for (uint32_t x = 0; x < 64; x++) {
                    const uint8_t* px = bytes + y * pitch + x * 4;
                    if (px[0] != r || px[1] != g || px[2] != b || px[3] != a) return false;
                }
            return true;
        };
        memset(bytes, 0xa5, pitch * 64);
        struct arcturus_engine_render_pass clear = passInto(rt, 2, 1, {1.0, 0.0, 0.5, 1.0}, {0, 0, 0, 0});
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, p, &clear, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        CHECK(everywhere(255, 0, 128, 255));
        arcturus_engine_cb_free(cb);
        memset(bytes, 0xa5, pitch * 64);
        struct arcturus_engine_render_pass green = passInto(rt, 2, 1, {0.0, 1.0, 0.0, 0.0}, {0, 0, 0, 0});
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_clear(cb, &green), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        CHECK(everywhere(0, 255, 0, 0));
        arcturus_engine_cb_free(cb);
        // blending through C: the program's setter and the pass's blend colour reach the registers; the fake runs the draw
        // (it cannot blend, so the bytes stay the clear's: the phone measures the blend)
        arcturus_engine_program_set_blend(p, 1, 0, 0, 11, 0, 1, 0, 0xf);   // rgb BlendColor * src + 0, alpha One
        struct arcturus_engine_render_pass blended = passInto(rt, 1, 1, {0, 0, 0, 0}, {0.25f, 0.5f, 0.75f, 1.0f});
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, p, &blended, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        arcturus_engine_cb_free(cb);
        arcturus_engine_program_set_blend(p, 1, 0, 0, 15, 0, 1, 0, 0xf);   // Source1Color of a stage with no second colour: refused at the draw
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, p, &blended, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
        CHECK(strstr(arcturus_engine_error(), "blend factor 15 reads a second source colour, and") != nullptr);
        arcturus_engine_cb_free(cb);
        arcturus_engine_program_set_blend(p, 0, 0, 0, 1, 0, 1, 0, 0xf);    // back to Metal's default for what follows
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), -1);
        CHECK(strcmp(arcturus_engine_error(), "a pass without a draw and with load action 1: only a Clear writes anything then") == 0);
        arcturus_engine_cb_free(cb);
    }
    // the refusals of a draw, each on its sentence, each on a fresh command buffer (a command buffer keeps its first error)
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 0, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "a draw of 0 vertices") == 0);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 7, 0, 2, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);   // no such primitive
    CHECK(strcmp(arcturus_engine_error(), "primitive 7: MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)") == 0);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 0, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "a draw of 0 instances") == 0);
    arcturus_engine_cb_free(cb);
    // a buffer bound at an index neither stage reads is ignored, as Metal ignores it: the draw completes
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 64);
    arcturus_engine_buffer* one[1] = {b};
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 1, one, nullptr, 1, nullptr, nullptr, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    // a fragment stage reading `constant float4& c [[buffer(0)]]` (tri_cflat_fs): refused by name with nothing bound there,
    // drawn with the buffer bound, which the command buffer keeps alive although the caller frees it before the commit
    std::vector<uint8_t> cfsBc = readFile("out/host/kernels/tri_cflat_fs.bc");
    CHECK(!cfsBc.empty());
    arcturus_engine_program* cp = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), cfsBc.data(), cfsBc.size(), 70);
    CHECK(cp != nullptr);
    if (cp == nullptr) std::printf("       %s\n", arcturus_engine_error());
    if (cp != nullptr) {
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, cp, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
        CHECK(strstr(arcturus_engine_error(), ": no buffer bound at index 0 (its constant buffer)") != nullptr);
        arcturus_engine_cb_free(cb);
        arcturus_engine_buffer* colour = arcturus_engine_buffer_new(d, 16);
        arcturus_engine_buffer* fsTable[1] = {colour};
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, cp, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, fsTable, nullptr, 1), 0);
        arcturus_engine_buffer_free(colour);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        CHECK(arcturus_engine_cb_error(cb)[0] == 0);
        arcturus_engine_cb_free(cb);
        arcturus_engine_program_free(cp);
    }
    arcturus_engine_buffer_free(b);
    // a [[stage_in]] program: tri_attr_vs refused while its attributes are undescribed, drawn once the descriptor is set
    std::vector<uint8_t> avsBc = readFile("out/host/kernels/tri_attr_vs.bc"), cfs = readFile("out/host/kernels/tri_color_fs.bc");
    arcturus_engine_program* ap = arcturus_engine_program_new_bitcode(avsBc.data(), avsBc.size(), cfs.data(), cfs.size(), 70);
    CHECK(ap != nullptr);
    if (ap != nullptr) {
        arcturus_engine_buffer* vb = arcturus_engine_buffer_new(d, 72);
        arcturus_engine_buffer* vsTable[1] = {vb};
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, ap, &pass, nullptr, nullptr, 3, 0, 6, 1, vsTable, nullptr, 1, nullptr, nullptr, 0), -1);
        CHECK(strstr(arcturus_engine_error(), "reads [[attribute(0)]], which the vertex descriptor does not describe") != nullptr);
        arcturus_engine_cb_free(cb);
        CHECK_EQ(arcturus_engine_program_set_vertex_attribute(ap, 31, 29, 0, 0), -1);
        CHECK_EQ(arcturus_engine_program_set_vertex_attribute(ap, 0, 29, 0, 0), 0);    // Float2 at 0
        CHECK_EQ(arcturus_engine_program_set_vertex_attribute(ap, 1, 9, 8, 0), 0);     // UChar4Normalized at 8
        CHECK_EQ(arcturus_engine_program_set_vertex_layout(ap, 0, 12, 1, 1), 0);       // stride 12, per vertex
        cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_draw(cb, ap, &pass, nullptr, nullptr, 3, 0, 6, 1, vsTable, nullptr, 1, nullptr, nullptr, 0), 0);
        arcturus_engine_buffer_free(vb);   // kept by the command buffer
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        arcturus_engine_cb_free(cb);
        arcturus_engine_program_free(ap);
    }
    arcturus_engine_texture* plain = arcturus_engine_texture_new(d, 2, 70, 64, 64, 3);
    struct arcturus_engine_render_pass notRt = passInto(plain, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &notRt, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "the 64 x 64 RGBA8Unorm texture was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it") == 0);
    arcturus_engine_cb_free(cb);
    arcturus_engine_texture_free(plain);
    struct arcturus_engine_render_pass none = passInto(nullptr, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &none, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "a render pass with no attachment at all: nothing to draw into") == 0);
    arcturus_engine_cb_free(cb);
    struct arcturus_engine_viewport outside = {64, 0, 64, 64, 0, 1};
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, &outside, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "viewport (64.000000, 0.000000, 64.000000, 64.000000) covers no pixel of the 64 x 64 target") == 0);
    arcturus_engine_cb_free(cb);
    // the texture freed while a draw over it is in flight: the command buffer keeps its memory
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_texture_free(rt);
    arcturus_engine_program_free(p);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// A sampling fragment function through C: tri_color_vs + tri_tex_fs linked, its texture and sampler reported as the
// program's resources, drawn with both bound through arcturus_engine_cb_draw2, refused by name with either missing
TEST(c_api_draw_with_a_fragment_texture) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_color_vs.bc"), fsBc = readFile("out/host/kernels/tri_tex_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's textured draw did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    CHECK(!vsBc.empty() && !fsBc.empty());
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(p != nullptr);
    if (p == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_close(d);
        return;
    }
    CHECK_EQ(arcturus_engine_program_resource_count(p, 1), 2u);   // the fragment stage's texture 0 and sampler 0
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
    arcturus_engine_texture* tex = arcturus_engine_texture_new(d, 2, 70, 4, 4, 1);
    struct arcturus_engine_sampler_desc sd = {};
    sd.normalized_coordinates = 1;
    sd.lod_max_clamp = 1000.0f;
    sd.max_anisotropy = 1;
    arcturus_engine_sampler* s = arcturus_engine_sampler_new(d, &sd);
    CHECK(rt != nullptr && tex != nullptr && s != nullptr);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = passInto(rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw2(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0, &tex, 1, &s, 1), 0);
    arcturus_engine_texture_free(tex);   // the command buffer keeps what the draw samples
    tex = nullptr;
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    // nothing bound: drawn with the queue's null texture and the all-zero sampler in their place, and completed
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_sampler_free(s);
    arcturus_engine_texture_free(rt);
    arcturus_engine_program_free(p);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// A sampling vertex function through C: tri_vtex_vs + tri_color_fs, its texture and sampler set by
// arcturus_engine_cb_set_vertex_textures for the draws after it. That they reach the draw is shown by the refusal of an
// integer texture there (the twin: the same call with a float one draws), and that they stay by a second draw.
TEST(c_api_draw_with_a_vertex_texture) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_vtex_vs.bc"), fsBc = readFile("out/host/kernels/tri_color_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's vertex texture did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    CHECK(!vsBc.empty() && !fsBc.empty());
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(p != nullptr);
    if (p == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_close(d);
        return;
    }
    CHECK_EQ(arcturus_engine_program_resource_count(p, 0), 2u);   // the vertex stage's texture 0 and sampler 0
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
    arcturus_engine_texture* tex = arcturus_engine_texture_new(d, 2, 70, 4, 1, 1);
    arcturus_engine_texture* ints = arcturus_engine_texture_new(d, 2, 53, 4, 1, 1);   // R32Uint
    struct arcturus_engine_sampler_desc sd = {};
    sd.normalized_coordinates = 1;
    sd.lod_max_clamp = 1000.0f;
    sd.max_anisotropy = 1;
    arcturus_engine_sampler* s = arcturus_engine_sampler_new(d, &sd);
    CHECK(rt != nullptr && tex != nullptr && ints != nullptr && s != nullptr);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = passInto(rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    arcturus_engine_cb_set_vertex_textures(cb, &ints, 1, &s, 1);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), -1);
    CHECK(strstr(arcturus_engine_error(), "texture 0 is R32Uint (uint); tri_vtex_vs reads it as texture2d<float>") != nullptr);
    if (strstr(arcturus_engine_error(), "R32Uint") == nullptr) std::printf("       %s\n", arcturus_engine_error());
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    arcturus_engine_cb_set_vertex_textures(cb, &tex, 1, &s, 1);
    arcturus_engine_texture_free(tex);   // the command buffer keeps what it was given
    tex = nullptr;
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_sampler_free(s);
    arcturus_engine_texture_free(ints);
    arcturus_engine_texture_free(rt);
    arcturus_engine_program_free(p);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// A pipeline with no fragment function through C: NULL fragment bitcode is the built-in null_fs, which links with any
// vertex stage and writes nothing, drawn into a pass of depth alone. The control first: tri_flat's own FS is a stage
// that writes [[color(0)]], the built-in one writes none.
TEST(c_api_pipeline_without_a_fragment_function) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_flat_vs.bc"), fsBc = readFile("out/host/kernels/tri_flat_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's depth-only pipeline did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    arcturus_engine_program* withFs = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 0);
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), nullptr, 0, 0);
    CHECK(withFs != nullptr && p != nullptr);
    if (p == nullptr || withFs == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_close(d);
        return;
    }
    CHECK(strstr(arcturus_engine_program_name(withFs), "tri_flat_fs") != nullptr);
    CHECK(strstr(arcturus_engine_program_name(p), "null_fs") != nullptr);
    arcturus_engine_texture* depth = arcturus_engine_texture_new(d, 2, 252, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    CHECK(depth != nullptr);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = {};
    pass.depth = depth;
    pass.depth_load_action = 2;
    pass.depth_store_action = 1;
    pass.clear_depth = 1.0;
    pass.depth_state_set = 1;
    pass.depth_compare = 1;
    pass.depth_write = 1;
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    if (arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_ERROR) std::printf("       %s\n", arcturus_engine_error());
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_texture_free(depth);
    arcturus_engine_program_free(p);
    arcturus_engine_program_free(withFs);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// Multisampling through C: a 4x texture, a program set to 4 samples drawing into it (refused before the count is set,
// the control), and the resolve by arcturus_engine_cb_blit into a texture of one sample; a count of 3 refused by name.
TEST(c_api_multisample_draw_and_resolve) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_flat_vs.bc"), fsBc = readFile("out/host/kernels/tri_flat_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's multisampling did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    arcturus_engine_texture* ms = arcturus_engine_texture_new_multisample(d, 70, 64, 64, 4, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    arcturus_engine_texture* out = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET | 1);
    CHECK(p != nullptr && ms != nullptr && out != nullptr);
    CHECK_EQ(arcturus_engine_texture_samples(ms), 4u);
    CHECK_EQ(arcturus_engine_texture_samples(out), 1u);
    CHECK(arcturus_engine_texture_new_multisample(d, 70, 64, 64, 3, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "with 3 samples") != nullptr);
    CHECK_EQ(arcturus_engine_program_set_samples(p, 3), -1);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = {};
    pass.color0 = ms;
    pass.load_action = 2;
    pass.store_action = 1;
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    // a pipeline of one sample draws at the attachments' four (render_test says why)
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    arcturus_engine_cb_free(cb);
    CHECK_EQ(arcturus_engine_program_set_samples(p, 4), 0);
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw(cb, p, &pass, nullptr, nullptr, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0), 0);
    CHECK_EQ(arcturus_engine_cb_blit(cb, ms, 0, 0, 0, 64, 64, out, 0, 0, 0, 64, 64, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_texture_free(out);
    arcturus_engine_texture_free(ms);
    arcturus_engine_program_free(p);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// A texture over an IOSurface through C: the refusals reach the caller by name (the drawing into a surface is
// render_test's, over the fake's surfaces)
TEST(c_api_texture_over_an_iosurface_refuses_by_name) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    CHECK(arcturus_engine_texture_new_iosurface(d, 1234, 0, 80, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "IOSurface 1234: the driver gave no buffer for it: no such surface") != nullptr);
    CHECK(arcturus_engine_texture_new_iosurface(d, 1234, 1, 80, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET) == nullptr);
    CHECK(strstr(arcturus_engine_error(), "plane 1 of IOSurface 1234: a single-plane surface (plane 0) is what is served") != nullptr);
    arcturus_engine_close(d);
}

// An indexed draw through C: tri_flat over three 16-bit indices with a base vertex of 3 (vertex_id = index + base, so
// T2), completed on the fake; and the refusals of no index buffer and of a base instance
TEST(c_api_indexed_draw) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_flat_vs.bc"), fsBc = readFile("out/host/kernels/tri_flat_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's indexed draw did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    arcturus_engine_buffer* ib = arcturus_engine_buffer_new(d, 6);
    CHECK(p != nullptr && rt != nullptr && ib != nullptr);
    const uint16_t idx[3] = {0, 1, 2};
    memcpy(arcturus_engine_buffer_contents(ib), idx, sizeof idx);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = passInto(rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw_indexed(cb, p, &pass, nullptr, nullptr, 3, 3, 0, ib, 0, 1, 3, 0, nullptr, nullptr, 0, nullptr, nullptr, 0, nullptr, 0,
                                          nullptr, 0), 0);
    arcturus_engine_buffer_free(ib);   // the command buffer keeps the indices
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw_indexed(cb, p, &pass, nullptr, nullptr, 3, 3, 0, nullptr, 0, 1, 0, 0, nullptr, nullptr, 0, nullptr, nullptr, 0, nullptr, 0,
                                          nullptr, 0), -1);
    CHECK(strcmp(arcturus_engine_error(), "an indexed draw with no index buffer") == 0);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(q);
    arcturus_engine_texture_free(rt);
    arcturus_engine_program_free(p);
    arcturus_engine_close(d);
}

// A fragment function's own constexpr sampler through C: the draw binds a texture and no sampler at all, and the
// program's own sampler fills index 0 (the fake judges the sampler table it is in)
TEST(c_api_draw_with_a_constexpr_sampler) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    std::vector<uint8_t> vsBc = readFile("out/host/kernels/tri_color_vs.bc"), fsBc = readFile("out/host/kernels/tri_ctex_fs.bc");
    if (!arcturus_engine_has_compiler()) {
        std::printf("       (no compiler in this build: the C interface's constexpr sampler draw did not run)\n");
        arcturus_engine_close(d);
        return;
    }
    arcturus_engine_program* p = arcturus_engine_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(p != nullptr);
    if (p == nullptr) {
        std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_close(d);
        return;
    }
    arcturus_engine_texture* rt = arcturus_engine_texture_new(d, 2, 70, 64, 64, ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET);
    arcturus_engine_texture* tex = arcturus_engine_texture_new(d, 2, 70, 4, 4, 1);
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    struct arcturus_engine_render_pass pass = passInto(rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0});
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_draw2(cb, p, &pass, nullptr, nullptr, 3, 0, 6, 1, nullptr, nullptr, 0, nullptr, nullptr, 0, &tex, 1, nullptr, 0), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    arcturus_engine_cb_free(cb);
    arcturus_engine_queue_free(q);
    arcturus_engine_texture_free(tex);
    arcturus_engine_texture_free(rt);
    arcturus_engine_program_free(p);
    arcturus_engine_close(d);
}

// currentAllocatedSize: what the device has asked the GPU for and not given back -- a buffer's pages counted while it
// lives (5000 bytes are two pages) and not after; the twin is the second buffer, which moves the count by its own size.
TEST(c_api_the_device_counts_what_it_has_allocated) {
    arcturus_engine_device* d = arcturus_engine_open_fake();
    CHECK(d != nullptr);
    if (d == nullptr) return;
    const uint64_t before = arcturus_engine_device_allocated_bytes(d);
    arcturus_engine_buffer* a = arcturus_engine_buffer_new(d, 5000);
    CHECK_EQ(arcturus_engine_device_allocated_bytes(d) - before, 16384ull);
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 20000);
    CHECK_EQ(arcturus_engine_device_allocated_bytes(d) - before, 49152ull);
    arcturus_engine_buffer_free(a);
    CHECK_EQ(arcturus_engine_device_allocated_bytes(d) - before, 32768ull);
    arcturus_engine_buffer_free(b);
    CHECK_EQ(arcturus_engine_device_allocated_bytes(d), before);
    arcturus_engine_close(d);
}

// a grid counted in threads: whole groups and one short group are the kernel as compiled, one dispatch; a partial last
// group is up to eight, each thread told its place in the whole grid; a grid of no threads and one past 32 bits refused
TEST(c_api_a_grid_in_threads_may_end_in_partial_groups) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    std::vector<uint8_t> bc = readFile("out/host/kernels/fill_id.bc");
    arcturus_engine_kernel* k = arcturus_engine_kernel_compile_bitcode(bc.data(), bc.size());
    CHECK(k != nullptr);
    if (k == nullptr) return;
    arcturus_engine_buffer* both[2] = {arcturus_engine_buffer_new(d, 4 * 4096), arcturus_engine_buffer_new(d, 64)};
    const uint64_t offsets[2] = {0, 0};
    auto grid = [&](std::array<uint64_t, 3> threads, std::array<uint64_t, 3> size) {
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        const int r = arcturus_engine_cb_dispatch_threads(cb, k, threads.data(), size.data(), both, offsets, 2, nullptr, 0, nullptr, 0);
        if (r == 0) {
            arcturus_engine_cb_commit(cb, nullptr, nullptr);
            arcturus_engine_cb_wait(cb);
            CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        }
        arcturus_engine_cb_free(cb);
        return r;
    };
    CHECK_EQ(grid({64, 32, 1}, {8, 8, 1}), 0);
    CHECK_EQ(grid({5, 32, 1}, {32, 8, 1}), 0);
    CHECK_EQ(grid({33, 1, 1}, {32, 1, 1}), 0);
    CHECK_EQ(grid({13, 11, 7}, {4, 4, 4}), 0);
    CHECK_EQ(grid({8, 0, 1}, {8, 8, 1}), -1);
    CHECK_EQ(grid({8, 8, 1}, {8, 8, 0}), -1);
    CHECK_EQ(grid({(1ull << 32) + 8, 1, 1}, {8, 1, 1}), -1);   // (would have run as 8)
    CHECK(std::strstr(arcturus_engine_error(), "counts to") != nullptr);
    for (arcturus_engine_buffer* b : both) arcturus_engine_buffer_free(b);
    arcturus_engine_kernel_free(k);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// a depth resolve: a draw over the window that samples the samples, whole on the Adreno of the tests; what is no depth
// resolve refused by name
TEST(c_api_a_depth_texture_is_copied) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_texture* from = arcturus_engine_texture_new(d, 2, 252, 200, 120, 5);
    arcturus_engine_texture* to = arcturus_engine_texture_new(d, 2, 252, 100, 60, 5);
    arcturus_engine_texture* both = arcturus_engine_texture_new(d, 2, 260, 200, 120, 5);
    arcturus_engine_texture* twin = arcturus_engine_texture_new(d, 2, 260, 200, 120, 5);
    arcturus_engine_texture* many = arcturus_engine_texture_new_multisample(d, 252, 200, 120, 4, 4);
    arcturus_engine_texture* layers = arcturus_engine_texture_new_array(d, 252, 64, 64, 4, 5);
    arcturus_engine_buffer* rows = arcturus_engine_buffer_new(d, 200 * 120 * 4);
    CHECK(from != nullptr && to != nullptr && both != nullptr && many != nullptr && layers != nullptr && rows != nullptr);
    if (from == nullptr || to == nullptr || both == nullptr || many == nullptr || layers == nullptr || rows == nullptr) return;
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    arcturus_engine_render_pass pass{};
    pass.depth = from, pass.depth_load_action = 2, pass.clear_depth = 0.5, pass.depth_store_action = 1;
    CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), 0);
    CHECK_EQ(arcturus_engine_cb_copy_slice(cb, from, 0, 0, 100, 60, 100, 60, to, 0, 0, 0, 0), 0);
    CHECK_EQ(arcturus_engine_cb_copy_slice(cb, from, 0, 0, 7, 9, 30, 20, to, 0, 0, 70, 40), 0);
    CHECK_EQ(arcturus_engine_cb_copy_rows_out(cb, rows, 0, 800, 0, from, 0, 0, 0, 0, 200, 120, 1), 0);
    CHECK_EQ(arcturus_engine_cb_copy_rows_out(cb, rows, 200 * 120 * 4 - 40, 0, 0, from, 0, 190, 119, 0, 10, 1, 1), 0);
    CHECK_EQ(arcturus_engine_cb_copy_rows_in(cb, rows, 0, 800, 0, from, 0, 0, 0, 0, 200, 120, 1), 0);
    CHECK_EQ(arcturus_engine_cb_copy_rows_in(cb, rows, 12, 800, 0, to, 0, 50, 20, 0, 50, 40, 1), 0);
    // (the other planes, and one combined texture into another)
    for (const unsigned plane : {ARCTURUS_ENGINE_PLANE_DEPTH16, ARCTURUS_ENGINE_PLANE_STENCIL}) {
        CHECK_EQ(arcturus_engine_cb_copy_plane_in(cb, rows, 2, 402, both, plane, 0, 10, 20, 0, 150, 90), 0);
        CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, rows, 2, 402, both, plane, 0, 10, 20, 0, 150, 90), 0);
    }
    CHECK_EQ(arcturus_engine_cb_copy_slice(cb, both, 0, 0, 0, 0, 60, 60, twin, 0, 0, 30, 30), 0);
    // (a layer of a shadow map's cascades, into another of them too)
    CHECK_EQ(arcturus_engine_cb_copy_slice(cb, from, 0, 0, 0, 0, 64, 64, layers, 2, 0, 0, 0), 0);
    CHECK_EQ(arcturus_engine_cb_copy_slice(cb, layers, 2, 0, 0, 0, 64, 64, layers, 3, 0, 0, 0), 0);
    CHECK_EQ(arcturus_engine_cb_copy_rows_out(cb, rows, 0, 256, 0, layers, 0, 0, 0, 3, 64, 64, 1), 0);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) std::printf("       %s\n", arcturus_engine_cb_error(cb));
    arcturus_engine_cb_free(cb);
    // what does not lie inside, and what would lose something, is refused, and the command buffer with it
    const auto refuses = [&](const char* why, auto copy) {
        arcturus_engine_cb* bad = arcturus_engine_cb_new(q);
        CHECK_EQ(copy(bad), -1);
        CHECK(std::strstr(arcturus_engine_error(), why) != nullptr);
        if (std::strstr(arcturus_engine_error(), why) == nullptr) std::printf("       %s\n", arcturus_engine_error());
        arcturus_engine_cb_commit(bad, nullptr, nullptr);
        CHECK(arcturus_engine_cb_status(bad) == ARCTURUS_ENGINE_ERROR);
        arcturus_engine_cb_free(bad);
    };
    refuses("outside it", [&](auto* c) { return arcturus_engine_cb_copy_slice(c, from, 0, 0, 150, 0, 60, 60, to, 0, 0, 0, 0); });
    refuses("outside it", [&](auto* c) { return arcturus_engine_cb_copy_slice(c, from, 0, 0, 0, 0, 60, 60, to, 0, 0, 50, 0); });
    refuses("into itself", [&](auto* c) { return arcturus_engine_cb_copy_slice(c, from, 0, 0, 0, 0, 60, 60, from, 0, 0, 100, 0); });
    refuses("has not", [&](auto* c) { return arcturus_engine_cb_copy_slice(c, layers, 4, 0, 0, 0, 60, 60, to, 0, 0, 0, 0); });
    refuses("stencil", [&](auto* c) { return arcturus_engine_cb_copy_slice(c, both, 0, 0, 0, 0, 60, 60, to, 0, 0, 0, 0); });
    refuses("one sample", [&](auto* c) { return arcturus_engine_cb_copy_rows_out(c, rows, 0, 800, 0, many, 0, 0, 0, 0, 200, 120, 1); });
    refuses("do not lie", [&](auto* c) { return arcturus_engine_cb_copy_rows_out(c, rows, 4, 800, 0, from, 0, 0, 0, 0, 200, 120, 1); });
    refuses("do not lie", [&](auto* c) { return arcturus_engine_cb_copy_rows_out(c, rows, 0, 796, 0, from, 0, 0, 0, 0, 200, 2, 1); });
    refuses("do not lie", [&](auto* c) { return arcturus_engine_cb_copy_rows_out(c, rows, ~0ull - 3, 800, 0, from, 0, 0, 0, 0, 200, 1, 1); });
    for (arcturus_engine_texture* t : {from, to, both, twin, many, layers}) arcturus_engine_texture_free(t);
    arcturus_engine_buffer_free(rows);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// The planes of depth textures to and from a buffer's rows, by the bytes: the processor's device runs what a GPU would
TEST(c_api_the_planes_of_a_depth_texture_are_rows) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_processor();
    CHECK(d != nullptr);
    if (d == nullptr) return;
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    constexpr unsigned W = 100, H = 60, kRow = 128;                // (a row's texels in the buffers)
    arcturus_engine_texture* both[2] = {arcturus_engine_texture_new(d, 2, 260, W, H, 5), arcturus_engine_texture_new(d, 2, 260, W, H, 5)};
    arcturus_engine_texture* deep = arcturus_engine_texture_new(d, 2, 252, W, H, 5);
    arcturus_engine_buffer *in = arcturus_engine_buffer_new(d, kRow * H * 4), *out = arcturus_engine_buffer_new(d, kRow * H * 4);
    CHECK(both[0] != nullptr && both[1] != nullptr && deep != nullptr && in != nullptr && out != nullptr);
    uint8_t *from = static_cast<uint8_t*>(arcturus_engine_buffer_contents(in)), *to = static_cast<uint8_t*>(arcturus_engine_buffer_contents(out));
    for (uint32_t i = 0; i < kRow * H * 4; i++) from[i] = uint8_t((i * 2654435761u) >> 13);
    const auto run = [&](auto work) {
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        work(cb);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) std::printf("       %s\n", arcturus_engine_cb_error(cb));
        arcturus_engine_cb_free(cb);
    };
    const auto clear = [&](arcturus_engine_cb* cb, arcturus_engine_texture* t, bool stencil) {
        arcturus_engine_render_pass pass{};
        pass.depth = t, pass.depth_load_action = 2, pass.clear_depth = 0.25, pass.depth_store_action = 1;
        if (stencil) pass.stencil = t, pass.stencil_load_action = 2, pass.clear_stencil = 0x77, pass.stencil_store_action = 1;
        CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), 0);
    };
    // the texels of BYTES each in the W x H at X, Y of the texture are the source's, those outside it REST
    const auto rowsAre = [&](uint32_t bytes, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t offset, uint32_t rest) {
        uint32_t wrong = 0;
        for (uint32_t v = 0; v < H; v++) {
            for (uint32_t u = 0; u < W; u++) {
                const bool inside = u >= x && u < x + w && v >= y && v < y + h;
                const void* is = inside ? static_cast<const void*>(from + offset + ((v - y) * kRow + u - x) * bytes) : &rest;
                wrong += memcmp(to + (v * kRow + u) * bytes, is, bytes) != 0;
            }
        }
        return wrong;
    };
    for (const uint32_t skew : {0u, 1u, 3u}) {
        // 16 bits a depth, each of them back as it went, from a place that is no whole word
        run([&](auto* cb) {
            clear(cb, deep, false);
            CHECK_EQ(arcturus_engine_cb_copy_plane_in(cb, in, 2 * skew, 2 * kRow, deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 9, 5, 0, 70, 41), 0);
            CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, 2 * kRow, deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H), 0);
        });
        CHECK_EQ(rowsAre(2, 9, 5, 70, 41, 2 * skew, 16384), 0u);
        // a stencil's bytes, and the depth beside them as it was
        run([&](auto* cb) {
            clear(cb, both[0], true);
            CHECK_EQ(arcturus_engine_cb_copy_plane_in(cb, in, skew, kRow, both[0], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 3, 7, 0, 61, 33), 0);
            CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, kRow, both[0], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H), 0);
        });
        CHECK_EQ(rowsAre(1, 3, 7, 61, 33, skew, 0x77), 0u);
        run([&](auto* cb) { CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, 4 * kRow, both[0], ARCTURUS_ENGINE_PLANE_DEPTH, 0, 0, 0, 0, W, H), 0); });
        CHECK_EQ(rowsAre(4, 0, 0, 0, 0, 0, 0x3e800000), 0u);
        // out to a place that is no whole word either, and nothing beside it
        memset(to, 0xee, kRow * H);
        run([&](auto* cb) { CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, kRow + skew, kRow, both[0], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 3, 7, 0, 61, 33), 0); });
        uint32_t wrong = 0;
        for (uint32_t i = 0; i < kRow * H; i++) {
            const uint32_t u = (i - skew) % kRow, v = (i - skew) / kRow - 1;
            wrong += to[i] != (i >= kRow + skew && u < 61 && v < 33 ? from[skew + v * kRow + u] : 0xee);
        }
        CHECK_EQ(wrong, 0u);
    }
    // one texture into another: its depths and its stencil
    run([&](auto* cb) {
        clear(cb, both[0], true), clear(cb, both[1], true);
        CHECK_EQ(arcturus_engine_cb_copy_plane_in(cb, in, 0, kRow, both[0], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H), 0);
        CHECK_EQ(arcturus_engine_cb_copy_plane_in(cb, in, 0, 2 * kRow, both[0], ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H), 0);
        CHECK_EQ(arcturus_engine_cb_copy_slice(cb, both[0], 0, 0, 0, 0, 50, 40, both[1], 0, 0, 20, 10), 0);
        CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, kRow, both[1], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H), 0);
    });
    CHECK_EQ(rowsAre(1, 20, 10, 50, 40, 0, 0x77), 0u);
    run([&](auto* cb) { CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, 2 * kRow, both[1], ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H), 0); });
    CHECK_EQ(rowsAre(2, 20, 10, 50, 40, 0, 16384), 0u);
    arcturus_engine_cb* bad = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_copy_plane_out(bad, out, 0, kRow, deep, ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H), -1);
    CHECK(std::strstr(arcturus_engine_error(), "has no plane 2") != nullptr);
    CHECK_EQ(arcturus_engine_cb_copy_plane_out(bad, out, 1, 2 * kRow, deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H), -1);
    CHECK_EQ(arcturus_engine_cb_copy_plane_in(bad, in, kRow * H * 4 - 60, kRow, both[0], ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, 61, 1), -1);
    CHECK(std::strstr(arcturus_engine_error(), "stencil bytes") != nullptr);
    arcturus_engine_cb_free(bad);
    for (arcturus_engine_texture* t : {both[0], both[1], deep}) arcturus_engine_texture_free(t);
    arcturus_engine_buffer_free(in);
    arcturus_engine_buffer_free(out);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// A stencil resolved, by the values: each sample of the processor's device is written where it lies, and the stencil that comes
// out is that of the sample the filter names -- its first, the one nearest, the one farthest --, over a part of it and whole
TEST(c_api_a_multisample_stencil_is_resolved) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_processor();
    CHECK(d != nullptr);
    if (d == nullptr) return;
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    constexpr unsigned W = 70, H = 40, kRow = 128;
    arcturus_engine_texture* one = arcturus_engine_texture_new(d, 2, 260, W, H, 5);
    arcturus_engine_buffer* out = arcturus_engine_buffer_new(d, kRow * H);
    const auto* seen = static_cast<const uint8_t*>(arcturus_engine_buffer_contents(out));
    for (const unsigned samples : {2u, 4u}) {
        arcturus_engine_texture* many = arcturus_engine_texture_new_multisample(d, 260, W, H, samples, 4);
        CHECK(many != nullptr && one != nullptr);
        if (many == nullptr || one == nullptr) return;
        auto* const depths = reinterpret_cast<uint8_t*>(uintptr_t(arcturus_engine_texture_gpu_address(many)));
        const arcturus::engine::layout::Plane stencils = arcturus::engine::layout::stencilPlane(W, H, samples);
        const uint64_t pitch = (uint64_t(W) * 4 * samples + 64 * 4 * samples - 1) / (64 * 4 * samples) * (64 * 4 * samples);
        uint8_t* const plane = depths + ((H + 15) / 16 * 16 * pitch + 4095) / 4096 * 4096;
        const auto hash = [&](uint32_t x, uint32_t y, uint32_t s) { return (x * 73856093u ^ y * 19349663u ^ s * 83492791u) * 2654435761u; };
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                for (uint32_t s = 0; s < samples; s++) {
                    const float z = float(hash(x, y, s) >> 12) / 1048576.0f;
                    memcpy(depths + y * pitch + (uint64_t(x) * samples + s) * 4, &z, 4);
                    plane[y * stencils.pitch + uint64_t(x) * samples + s] = uint8_t(hash(x, y, s + 9) >> 20);
                }
            }
        }
        for (unsigned filter = 0; filter < 3; filter++) {
            for (const bool whole : {true, false}) {
                const uint32_t w = whole ? W : 33, h = whole ? H : 21;
                arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
                arcturus_engine_render_pass pass{};
                pass.depth = pass.stencil = one, pass.depth_load_action = pass.stencil_load_action = 2, pass.clear_depth = 0.25, pass.clear_stencil = 0x5a;
                pass.depth_store_action = pass.stencil_store_action = 1;
                CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), 0);
                CHECK_EQ(arcturus_engine_cb_resolve_stencil(cb, many, one, whole ? 0 : w, whole ? 0 : h, filter), 0);
                CHECK_EQ(arcturus_engine_cb_copy_plane_out(cb, out, 0, kRow, one, ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H), 0);
                arcturus_engine_cb_commit(cb, nullptr, nullptr);
                arcturus_engine_cb_wait(cb);
                CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
                if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) std::printf("       %s\n", arcturus_engine_cb_error(cb));
                arcturus_engine_cb_free(cb);
                uint32_t wrong = 0;
                for (uint32_t y = 0; y < H; y++) {
                    for (uint32_t x = 0; x < W; x++) {
                        uint32_t which = 0;
                        for (uint32_t s = 1; s < samples && filter != 0; s++) {
                            const uint32_t is = hash(x, y, s) >> 12, was = hash(x, y, which) >> 12;
                            if (filter == 1 ? is < was : is > was) which = s;
                        }
                        wrong += seen[y * kRow + x] != (x < w && y < h ? uint8_t(hash(x, y, which + 9) >> 20) : 0x5a);
                    }
                }
                CHECK_EQ(wrong, 0u);
            }
        }
        arcturus_engine_cb* bad = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_resolve_stencil(bad, many, one, 0, 0, 3), -1);
        CHECK_EQ(arcturus_engine_cb_resolve_stencil(bad, one, one, 0, 0, 0), -1);
        CHECK(std::strstr(arcturus_engine_error(), "multisample") != nullptr);
        arcturus_engine_cb_free(bad);
        arcturus_engine_texture_free(many);
    }
    arcturus_engine_texture_free(one);
    arcturus_engine_buffer_free(out);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// the same as an Adreno is given it, whose model takes the packets and says what it does not know of them
TEST(c_api_a_multisample_stencil_is_resolved_on_an_adreno) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    for (const unsigned samples : {2u, 4u}) {
        arcturus_engine_texture* many = arcturus_engine_texture_new_multisample(d, 260, 200, 120, samples, 4);
        arcturus_engine_texture* one = arcturus_engine_texture_new(d, 2, 260, 200, 120, 5);
        for (unsigned filter = 0; filter < 3; filter++) {
            arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
            arcturus_engine_render_pass pass{};
            pass.depth = pass.stencil = many, pass.depth_load_action = pass.stencil_load_action = 2, pass.depth_store_action = pass.stencil_store_action = 1;
            CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), 0);
            CHECK_EQ(arcturus_engine_cb_resolve_stencil(cb, many, one, 0, 0, filter), 0);
            arcturus_engine_cb_commit(cb, nullptr, nullptr);
            arcturus_engine_cb_wait(cb);
            CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
            if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) std::printf("       %s\n", arcturus_engine_cb_error(cb));
            arcturus_engine_cb_free(cb);
        }
        arcturus_engine_texture_free(many);
        arcturus_engine_texture_free(one);
    }
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// The caller's rows into a depth texture and out of it, by the GPU, whose tiles they are not: 16 bits a depth, floats, a stencil's
// bytes; a part of a layer; and a call inside another command buffer's completion handler, which has to end
TEST(c_api_a_depth_textures_rows_are_the_callers) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_processor();
    CHECK(d != nullptr);
    if (d == nullptr) return;
    constexpr unsigned W = 256, H = 256;
    std::vector<uint16_t> in(W * H), out(W * H + 1, 0xeeee);
    for (uint32_t i = 0; i < W * H; i++) in[i] = uint16_t(i);
    arcturus_engine_texture *deep = arcturus_engine_texture_new(d, 2, 252, W, H, 5), *both = arcturus_engine_texture_new(d, 2, 260, W, H, 5);
    CHECK_EQ(arcturus_engine_texture_replace_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H, in.data(), 2 * W), 0);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H, out.data(), 2 * W), 0);
    CHECK(memcmp(in.data(), out.data(), 2 * W * H) == 0 && out[W * H] == 0xeeee);
    // a part, from rows an odd number of texels apart, over what is there
    CHECK_EQ(arcturus_engine_texture_replace_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 7, 9, 31, 3, in.data() + 1000, 2 * 33), 0);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H, out.data(), 2 * W), 0);
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) wrong += out[y * W + x] != (x - 7 < 31 && y - 9 < 3 ? in[1000 + (y - 9) * 33 + x - 7] : in[y * W + x]);
    }
    CHECK_EQ(wrong, 0u);
    std::vector<uint8_t> bytes(W * H), back(W * H);
    for (uint32_t i = 0; i < W * H; i++) bytes[i] = uint8_t(i * 7 + (i >> 8));
    CHECK_EQ(arcturus_engine_texture_replace_plane(both, ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H, bytes.data(), W), 0);
    CHECK_EQ(arcturus_engine_texture_read_plane(both, ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H, back.data(), W), 0);
    CHECK(bytes == back);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, ARCTURUS_ENGINE_PLANE_STENCIL, 0, 0, 0, 0, W, H, back.data(), W), -1);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, H, out.data(), 2 * W - 2), -1);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 1, 0, 0, W, H, out.data(), 2 * W), -1);
    CHECK_EQ(arcturus_engine_texture_read_plane(deep, 7, 0, 0, 0, 0, W, H, out.data(), 2 * W), -1);
    // in a handler
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_buffer* b = arcturus_engine_buffer_new(d, 64);
    struct Asked { arcturus_engine_texture* t; std::vector<uint16_t>* out; int result; } asked{deep, &out, 7};
    out.assign(W * H, 0);
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    CHECK_EQ(arcturus_engine_cb_fill(cb, b, 0, 64, 1), 0);
    arcturus_engine_cb_commit(cb, [](arcturus_engine_cb*, void* c) {
        auto* a = static_cast<Asked*>(c);
        a->result = arcturus_engine_texture_read_plane(a->t, ARCTURUS_ENGINE_PLANE_DEPTH16, 0, 0, 0, 0, W, 9, a->out->data(), 2 * W);
    }, &asked);
    arcturus_engine_cb_wait(cb);
    CHECK_EQ(asked.result, 0);
    CHECK(memcmp(in.data(), out.data(), 2 * W * 9) == 0);
    arcturus_engine_cb_free(cb);
    arcturus_engine_buffer_free(b);
    arcturus_engine_queue_free(q);
    arcturus_engine_texture_free(deep);
    arcturus_engine_texture_free(both);
    arcturus_engine_close(d);
    // where a depth texture is in tiles, the calls for any texture go the same way
    d = arcturus_engine_open_fake();
    deep = arcturus_engine_texture_new(d, 2, 252, 64, 64, 5);
    std::vector<float> floats(64 * 64);
    CHECK_EQ(arcturus_engine_texture_replace(deep, 0, 0, 64, 64, floats.data(), 256), 0);
    CHECK_EQ(arcturus_engine_texture_read(deep, 3, 5, 20, 30, floats.data(), 80), 0);
    CHECK_EQ(arcturus_engine_texture_read(deep, 3, 5, 62, 30, floats.data(), 256), -1);
    arcturus_engine_texture_free(deep);
    arcturus_engine_close(d);
}

TEST(c_api_a_multisample_depth_is_resolved) {
    if (!arcturus_engine_has_compiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_texture* many = arcturus_engine_texture_new_multisample(d, 252, 200, 120, 4, 4);
    arcturus_engine_texture* one = arcturus_engine_texture_new(d, 2, 252, 200, 120, 5);
    arcturus_engine_texture* small = arcturus_engine_texture_new(d, 2, 252, 100, 60, 5);
    arcturus_engine_texture* colour = arcturus_engine_texture_new(d, 2, 80, 200, 120, 5);
    CHECK(many != nullptr && one != nullptr && small != nullptr && colour != nullptr);
    if (many == nullptr || one == nullptr || small == nullptr || colour == nullptr) return;
    arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
    arcturus_engine_render_pass pass{};
    pass.depth = many, pass.depth_load_action = 2, pass.clear_depth = 0.5, pass.depth_store_action = 1;
    CHECK_EQ(arcturus_engine_cb_clear(cb, &pass), 0);
    for (unsigned filter = 0; filter < 3; filter++) CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, many, one, 0, 0, 0, 0, filter), 0);
    CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, many, one, 0, 0, 0, 0, 3), -1);
    CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, many, small, 0, 0, 0, 0, 0), -1);
    CHECK(std::strstr(arcturus_engine_error(), "another size") != nullptr);
    CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, many, one, 1, 0, 0, 0, 0), -1);
    CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, one, one, 0, 0, 0, 0, 0), -1);
    CHECK_EQ(arcturus_engine_cb_resolve_depth(cb, many, colour, 0, 0, 0, 0, 0), -1);
    arcturus_engine_cb_commit(cb, nullptr, nullptr);
    arcturus_engine_cb_wait(cb);
    CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
    if (arcturus_engine_cb_status(cb) != ARCTURUS_ENGINE_COMPLETED) std::printf("       %s\n", arcturus_engine_cb_error(cb));
    arcturus_engine_cb_free(cb);
    for (arcturus_engine_texture* t : {many, one, small, colour}) arcturus_engine_texture_free(t);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

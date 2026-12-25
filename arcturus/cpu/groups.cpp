// SPDX-License-Identifier: MIT
#include "cpu/groups.hpp"

#include <algorithm>
#include <cstring>
#include <new>

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::groups {
namespace {

uint32_t threadsOf(const Dispatch& d) { return d.local[0] * d.local[1] * d.local[2]; }

// the lanes of X: COUNT threads from thread FIRST of group GROUP on
void fill(const Dispatch& d, uint32_t (*s)[kLanes], uint64_t group, uint32_t first, uint32_t count) {
    const uint32_t *groups = d.groups, *local = d.local, threads = threadsOf(d);
    uint32_t g[3] = {uint32_t(group % groups[0]), uint32_t(group / groups[0] % groups[1]), uint32_t(group / groups[0] / groups[1])};
    uint32_t t[3] = {first % local[0], first / local[0] % local[1], first / local[0] / local[1]};
    uint32_t index = first;
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t a = 0; a < 3; a++) s[kSysLocalX + a][i] = t[a], s[kSysGroupX + a][i] = g[a];
        s[kSysLocalIndex][i] = index;
        s[kSysSubgroupId][i] = first / kLanes;
        if (++t[0] == local[0]) t[0] = 0, t[1]++;
        if (t[1] == local[1]) t[1] = 0, t[2]++;
        if (++index == threads) {
            index = t[0] = t[1] = t[2] = 0;
            if (++g[0] == groups[0]) g[0] = 0, g[1]++;
            if (g[1] == groups[1]) g[1] = 0, g[2]++;
        }
    }
}

}  // namespace

Plan planOf(const Dispatch& d) {
    const uint32_t threads = threadsOf(d);
    const bool takesTurns = (headerOf(d.words).flags & kHasBarrier) != 0;
    const uint64_t total = uint64_t(d.groups[0]) * d.groups[1] * d.groups[2];
    Plan p{};
    p.packed = threads < kLanes && !takesTurns && d.sharedBytes == 0 && !d.crosses;
    p.perGroup = p.packed ? 1 : (threads + kLanes - 1) / kLanes;
    p.together = takesTurns ? p.perGroup : 1;
    p.work = p.packed ? (total * threads + kLanes - 1) / kLanes : total;
    p.share = uint32_t(std::max<uint64_t>(std::max<uint64_t>(1, 16 / p.perGroup), (p.work + 0xffffff) / 0x1000000));
    return p;
}

void runCpp(const Dispatch& d, const Plan& p, uint64_t from, uint64_t to, const Room& room) {
    const ProgramHeader& h = headerOf(d.words);
    const uint32_t threads = threadsOf(d);
    for (uint32_t b = 0; room.fresh && b < p.together; b++) {
        Batch& x = *new (&room.batches[b]) Batch;
        x.words = d.words, x.env = d.env;
        x.slots = room.slots + size_t(b) * h.slots * kLanes;
        x.shared = room.shared, x.sharedBytes = d.sharedBytes;
        x.scratch = room.scratch + size_t(b) * h.scratchBytes * kLanes;
        uint32_t (*s)[kLanes] = room.systems[b];
        memset(s, 0, sizeof room.systems[b]);
        for (uint32_t a = 0; a < 3; a++) {
            LANES s[kSysGroupsX + a][i] = d.groups[a];
            LANES s[kSysSizeX + a][i] = d.local[a];
        }
        LANES s[kSysNumSubgroups][i] = (threads + kLanes - 1) / kLanes;
        LANES s[kSysLane][i] = i;
        LANES s[kSysLanes][i] = kLanes;
        x.system = s;
        runPreamble(x);
    }
    auto begin = [&](uint32_t b, uint64_t group, uint32_t first, uint32_t count) {
        Batch& x = room.batches[b];
        fill(d, room.systems[b], group, first, count);
        x.active = x.covered = count == kLanes ? ~0u : (1u << count) - 1;
        start(x);
    };
    for (uint64_t w = from; w < to; w++) {
        if (p.packed) {
            const uint64_t first = w * kLanes, all = uint64_t(d.groups[0]) * d.groups[1] * d.groups[2] * threads;
            begin(0, first / threads, uint32_t(first % threads), uint32_t(std::min<uint64_t>(kLanes, all - first)));
            cpu::run(room.batches[0]);
            continue;
        }
        if (d.sharedBytes != 0) memset(room.shared, 0, d.sharedBytes);
        const bool turns = p.together > 1;
        uint32_t waiting = 0;
        for (uint32_t b = 0; b < p.perGroup; b++) {
            begin(turns ? b : 0, w, b * kLanes, std::min(kLanes, threads - b * kLanes));
            if (turns) waiting |= 1u << b;
            else while (cpu::run(room.batches[0])) {}
        }
        while (waiting != 0) {
            for (uint32_t m = waiting; m != 0; m &= m - 1) {
                const uint32_t b = uint32_t(__builtin_ctz(m));
                if (!cpu::run(room.batches[b])) waiting &= ~(1u << b);
            }
        }
    }
}
#ifndef ARCTURUS_ENGINE_RUST
void run(const Dispatch& d, const Plan& plan, uint64_t first, uint64_t last, const Room& room) { runCpp(d, plan, first, last, room); }
#endif

}  // namespace arcturus::engine::cpu::groups

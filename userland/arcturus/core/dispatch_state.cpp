// SPDX-License-Identifier: MIT
#include "core/dispatch_state.hpp"

#include <algorithm>

#include "core/refusal.hpp"

namespace arcturus::engine::dispatch_state {

State stateOf(const Kernel& k, const uint32_t* groups, const uint32_t local[3], const Bindings& b) {
    State s{};
    for (uint32_t i = 0; i < 3; i++) s.groups[i] = groups != nullptr ? groups[i] : 0, s.local[i] = local[i], s.fixed[i] = k.localSize[i];
    s.shared = std::max(k.sharedSize, b.sharedBytes);
    s.is = (groups == nullptr ? State::kIndirect : 0) | (k.localSizeVariable ? 0 : State::kFixed);
    return s;
}

Refusal checkCpp(const State& s) {
    using R = Refusal;
    uint64_t threads = 1;
    for (uint32_t i = 0; i < 3; i++) {
        const bool direct = (s.is & State::kIndirect) == 0;
        if (direct && s.groups[i] == 0) return {R::kNoGroups, 0, {i}};
        if (s.local[i] == 0 || s.local[i] > compute::kMaxLocalThreads) return {R::kSide, 0, {s.local[i], i}};
        const uint64_t along = uint64_t(s.groups[i]) * s.local[i];
        if (direct && along > UINT32_MAX) return {R::kGrid, 0, {along, i}};
        threads *= s.local[i];
    }
    if (threads > compute::kMaxLocalThreads) return {R::kThreads, 0, {threads}};
    const uint32_t *is = s.fixed, *asked = s.local;
    if ((s.is & State::kFixed) != 0 && !std::equal(is, is + 3, asked)) return {R::kFixedSize, 0, {is[0], is[1], is[2], asked[0], asked[1], asked[2]}};
    if (s.shared > compute::kMaxSharedBytes) return {R::kShared, 0, {s.shared}};
    return {};
}

std::string words(const Refusal& r, const char* kernel) {
    using R = Refusal;
    using refusal::n;
    auto size = [&](uint32_t at) { return n(r.n[at]) + "x" + n(r.n[at + 1]) + "x" + n(r.n[at + 2]); };
    auto along = [&](uint64_t axis) { return std::string(" along ") + "xyz"[axis]; };
    switch (r.what) {
    case R::kNoGroups: return "a grid of 0 work groups" + along(r.n[0]);
    case R::kSide: return "a threadgroup of " + n(r.n[0]) + along(r.n[1]) + ": 1 to " + n(compute::kMaxLocalThreads);
    case R::kGrid: return "a grid of " + n(r.n[0]) + " threads" + along(r.n[1]) + ": " + n(UINT32_MAX) + " is the most";
    case R::kThreads: return "a threadgroup of " + n(r.n[0]) + " threads: " + n(compute::kMaxLocalThreads) + " is the most";
    case R::kFixedSize: return std::string(kernel) + " fixes its threadgroup at " + size(0) + ", not " + size(3);
    case R::kShared: return std::string(kernel) + " with " + n(r.n[0]) + " bytes of threadgroup memory: a group has " + n(compute::kMaxSharedBytes);
    default: return "";
    }
}

#ifdef ARCTURUS_ENGINE_RUST
Refusal check(const State& s) { return checkRust(s); }
#else
Refusal check(const State& s) { return checkCpp(s); }
#endif

}  // namespace arcturus::engine::dispatch_state

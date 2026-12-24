// The GPU's memory as lists (gpu.cpp): what is chosen from the buffers kept for a next time, and what a submission names.
// Each in C++ (gpu_lists.cpp) and, with RUST=1, in Rust (rust/src/gpu_lists.rs), which is then the one used.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "arcturus-engine/gpu.hpp"

namespace arcturus::engine::gpu_lists {

// the buffer of POOL for WANT bytes with FLAGS: one of the very size, the last put back first; else, from 64 KB on, the
// smallest of those up to a quarter larger. pool.size(): none
size_t pickCpp(const std::vector<PooledBo>& pool, uint64_t want, uint32_t flags);
// how many of the oldest of POOL, which holds BYTES, go for no more than MOST_BYTES and MOST buffers to stay
size_t surplusCpp(const std::vector<PooledBo>& pool, uint64_t bytes, uint64_t mostBytes, size_t most);
// each buffer of BOS once, where it came first, with the flags of all its uses
void mergeCpp(std::vector<MsmSubmitBo>& bos);

#ifdef ARCTURUS_ENGINE_RUST
size_t pickRust(const std::vector<PooledBo>& pool, uint64_t want, uint32_t flags);
size_t surplusRust(const std::vector<PooledBo>& pool, uint64_t bytes, uint64_t mostBytes, size_t most);
void mergeRust(std::vector<MsmSubmitBo>& bos);
inline constexpr auto& pick = pickRust;
inline constexpr auto& surplus = surplusRust;
inline constexpr auto& merge = mergeRust;
#else
inline constexpr auto& pick = pickCpp;
inline constexpr auto& surplus = surplusCpp;
inline constexpr auto& merge = mergeCpp;
#endif

}  // namespace arcturus::engine::gpu_lists

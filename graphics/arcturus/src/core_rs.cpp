// The C++ interfaces of the parts that are in Rust (rust/): the vectors and strings the rest of the engine takes, made of
// what core_rs.hpp's calls give. Empty in a build without RUST=1.
//
// SPDX-License-Identifier: MIT
#include "core_rs.hpp"

#ifdef ARCTURUS_ENGINE_RUST

#include "arcturus-engine/gpu.hpp"
#include "arcturus-engine/metallib.hpp"
#include "arcturus-engine/pm4.hpp"
#include "gpu_lists.hpp"
#include "pvrtc.hpp"

namespace arcturus::engine {

bool MetalLibrary::parseRust(const uint8_t* data, size_t size) {
    functions_.clear();
    why_.clear();
    size_t slice = 0, sliceSize = 0;
    arcturus_rs_library library;
    int32_t r = arcturus_rs_metallib_open(data, size, &slice, &sliceSize, &library);
    if (r != 0) return refuse(arcturus_rs_metallib_why(r));
    data_ = data + slice;
    size_ = sliceSize;
    version_[0] = library.version[0];
    version_[1] = library.version[1];
    arcturus_rs_function f;
    while ((r = arcturus_rs_metallib_next(data_, size_, &library, &f)) == 0) {
        MetalFunction& to = functions_.emplace_back();
        to.name.assign(reinterpret_cast<const char*>(f.name), f.name_size);
        to.type = f.kind;
        for (int i = 0; i < 4; i++) to.air[i] = f.air[i];
        to.moduleOffset = f.module_offset;
        to.moduleSize = f.module_size;
    }
    return r < 0 || refuse(arcturus_rs_metallib_why(r));
}

bool MetalLibrary::bitcodeRust(const MetalFunction& f, const uint8_t** bytes, uint64_t* length) const {
    uint64_t at = 0;
    if (!arcturus_rs_metallib_bitcode(data_, size_, f.moduleOffset, f.moduleSize, &at, length)) return false;
    *bytes = data_ + at;
    return true;
}

namespace pm4 {

std::vector<std::pair<uint32_t, uint32_t>> ibRunsRust(const std::vector<uint32_t>& words, uint32_t max) {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (size_t start = 0; start < words.size();) {
        const size_t end = arcturus_rs_pm4_run_end(words.data(), words.size(), start, max);
        runs.emplace_back(uint32_t(start), uint32_t(end - start));
        start = end;
    }
    return runs;
}

}  // namespace pm4

namespace gpu_lists {

static_assert(sizeof(PooledBo) == 32 && offsetof(PooledBo, size) == 8 && offsetof(PooledBo, iova) == 16, "rust/src/gpu_lists.rs");
static_assert(sizeof(MsmSubmitBo) == 16 && offsetof(MsmSubmitBo, handle) == 4 && offsetof(MsmSubmitBo, presumed) == 8, "rust/src/gpu_lists.rs");

size_t pickRust(const std::vector<PooledBo>& pool, uint64_t want, uint32_t flags) {
    return arcturus_rs_pool_pick(pool.data(), pool.size(), want, flags);
}

size_t surplusRust(const std::vector<PooledBo>& pool, uint64_t bytes, uint64_t mostBytes, size_t most) {
    return arcturus_rs_pool_surplus(pool.data(), pool.size(), bytes, mostBytes, most);
}

void mergeRust(std::vector<MsmSubmitBo>& bos) {
    uint32_t few[256] = {};           // (most submissions': no memory is asked for)
    std::vector<uint32_t> many;
    size_t slots = 16;
    while (slots < 2 * bos.size()) slots *= 2;
    if (slots > 256) many.resize(slots);
    bos.resize(arcturus_rs_submit_merge(bos.data(), bos.size(), many.empty() ? few : many.data(), slots));
}

}  // namespace gpu_lists

void pvrtc::decodeRust(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba) {
    (void)arcturus_rs_pvrtc_decode(data, arcturus_rs_pvrtc_blocks_reached(w, h, bpp), w, h, bpp, rgba, size_t(w) * h);
}
}  // namespace arcturus::engine

#endif

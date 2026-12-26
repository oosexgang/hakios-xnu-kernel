// gpu_lists.hpp: the GPU's memory as lists, in C++.
//
// SPDX-License-Identifier: MIT
#include "core/gpu_lists.hpp"

namespace arcturus::engine::gpu_lists {

size_t pickCpp(const std::vector<PooledBo>& pool, uint64_t want, uint32_t flags) {
    size_t best = pool.size();
    const uint64_t most = want >= 65536 ? want + (want >> 2) : want;
    for (size_t i = pool.size(); i-- > 0;) {
        const PooledBo& p = pool[i];
        if (p.flags != flags || p.size < want || p.size > most) continue;
        if (p.size == want) return i;
        if (best == pool.size() || p.size < pool[best].size) best = i;
    }
    return best;
}

size_t surplusCpp(const std::vector<PooledBo>& pool, uint64_t bytes, uint64_t mostBytes, size_t most) {
    size_t gone = 0;
    for (; gone < pool.size() && (bytes > mostBytes || pool.size() - gone > most); gone++) bytes -= pool[gone].size;
    return gone;
}

void mergeCpp(std::vector<MsmSubmitBo>& bos) {
    size_t kept = 0;
    for (const MsmSubmitBo& bo : bos) {
        size_t at = 0;
        while (at < kept && bos[at].handle != bo.handle) at++;
        if (at < kept) bos[at].flags |= bo.flags;
        else bos[kept++] = bo;
    }
    bos.resize(kept);
}

}  // namespace arcturus::engine::gpu_lists

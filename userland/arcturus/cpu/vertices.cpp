// SPDX-License-Identifier: MIT
#include "cpu/vertices.hpp"

#include <algorithm>
#include <cstring>

#include "cpu/assemble.hpp"

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::vertices {

void shadeCpp(const Draw& d, uint64_t first, uint64_t last, const Room& room) {
    Rows& r = *room.rows;
    Batch x;
    x.words = d.words, x.env = d.env, x.slots = room.slots, x.scratch = room.scratch;
    x.system = r.systems, x.attributes = r.given, x.outputs = r.outputs;
    if (room.fresh) {
        memset(r.systems, 0, sizeof r.systems);
        memset(r.outputs, 0, sizeof r.outputs);
        LANES r.systems[kSysBaseVertex][i] = d.baseVertex;
        LANES r.systems[kSysFirstVertex][i] = d.baseVertex;
        LANES r.systems[kSysBaseInstance][i] = d.baseInstance;
        LANES r.systems[kSysLane][i] = i;
        LANES r.systems[kSysLanes][i] = kLanes;
        runPreamble(x);
    }
    for (; first < last; first += kLanes) {
        const uint32_t count = uint32_t(std::min<uint64_t>(kLanes, last - first));
        uint32_t *vertex = r.systems[kSysVertexId], *instance = r.systems[kSysInstanceId];
        LANES {
            const uint64_t at = first + i;
            const uint32_t v = uint32_t(at % d.perInstance);
            vertex[i] = i >= count ? 0 : d.named == nullptr ? d.firstVertex + v : d.named[v] + d.baseVertex;
            instance[i] = i >= count ? 0 : uint32_t(at / d.perInstance);
        }
        for (const attributes::Attribute* f = d.fetches; f != d.fetches + d.fetchCount; f++) {
            if (!f->perInstance) {
                attributes::fetch(*f, vertex, count, r.given + 4 * f->location);
                continue;
            }
            uint32_t step[kLanes];
            LANES step[i] = d.baseInstance + instance[i] / f->rate;
            attributes::fetch(*f, step, count, r.given + 4 * f->location);
        }
        x.active = x.covered = count == kLanes ? ~0u : (1u << count) - 1;
        start(x);
        while (run(x)) {}
        auto kept = [&](uint32_t output, uint32_t channels, float* to) {
            if (to != nullptr) assemble::keep(r.outputs + output, channels, count, reinterpret_cast<uint32_t*>(to) + first * channels);
        };
        kept(kOutPosition, 4, d.position);
        kept(kOutPointSize, 1, d.sizes);
        kept(kOutClip, 8, d.distances);
        kept(kOutVaryings, d.stride, d.varyings);
    }
}
#ifndef ARCTURUS_ENGINE_RUST
void shade(const Draw& d, uint64_t first, uint64_t last, const Room& room) { shadeCpp(d, first, last, room); }
#endif

}  // namespace arcturus::engine::cpu::vertices

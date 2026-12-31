// SPDX-License-Identifier: MIT
#include "cpu/assemble.hpp"

#include <algorithm>
#include <cstring>

namespace arcturus::engine::cpu::assemble {

// a word for each number of the range, or where few of a wide one are used a table of them, no more than half full
size_t placesFor(uint32_t count, const uint32_t range[2]) {
    const uint64_t span = uint64_t(range[1]) - range[0] + 1;
    if (span <= 1024 + 8 * uint64_t(count)) return size_t(span);
    size_t room = 64;
    while (room < 2 * size_t(count)) room *= 2;
    return room;
}

bool readCpp(const Indices& in, uint32_t* out, uint32_t range[2]) {
    const uint64_t all = in.bytes / (in.wide ? 4 : 2), have = all - std::min(in.from, all);
    uint32_t low = ~0u, high = 0;
    for (uint32_t i = 0; i < in.count; i++) {
        uint32_t v = 0;
        if (i < have) {
            if (in.wide) {
                memcpy(&v, in.data + 4 * (in.from + i), 4);
            } else {
                uint16_t s;
                memcpy(&s, in.data + 2 * (in.from + i), 2);
                v = s;
            }
        }
        out[i] = v;
        if (v != in.restart()) low = std::min(low, v), high = std::max(high, v);
    }
    range[0] = low, range[1] = high;
    return low <= high;
}

uint32_t onceCpp(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t range[2], uint32_t* places, size_t room, uint32_t* vertices) {
    std::fill(places, places + room, ~0u);
    const bool direct = room > uint64_t(range[1]) - range[0];
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t v = index[i];
        if (v == restart) continue;
        size_t at = v - range[0];
        if (!direct) {
            at = (v * 0x9e3779b1u) & (room - 1);
            while (places[at] != ~0u && vertices[places[at]] != v) at = (at + 1) & (room - 1);
        }
        if (places[at] == ~0u) places[at] = n, vertices[n++] = v;
        index[i] = places[at];
    }
    return n;
}

size_t primitivesCpp(Primitive kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out) {
    const uint32_t sides = sidesOf(kind);
    const bool strip = isStrip(kind);
    uint32_t held[2] = {}, run = 0;
    uint32_t* to = out;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t v = index[i];
        if (v == restart) {
            run = 0;
            continue;
        }
        if (run + 1 < sides) {
            held[run++] = v;
            continue;
        }
        if (sides == 1) {
            *to++ = v;
            continue;
        }
        if (sides == 2) {
            *to++ = held[0], *to++ = v;
            held[0] = v;
        } else {
            const bool odd = strip && (run & 1) != 0;   // (run counts the vertices before this one: 2 for the first triangle)
            *to++ = held[0];
            *to++ = odd ? v : held[1];
            *to++ = odd ? held[1] : v;
            held[0] = held[1], held[1] = v;
        }
        run = strip ? run + 1 : 0;
    }
    return size_t(to - out);
}

void keepCpp(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to) {
    for (uint32_t c = 0; c < channels; c++) {
        for (uint32_t i = 0; i < count; i++) to[i * channels + c] = from[c][i];
    }
}

#ifndef ARCTURUS_ENGINE_RUST
bool read(const Indices& in, uint32_t* out, uint32_t range[2]) { return readCpp(in, out, range); }
uint32_t once(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t range[2], uint32_t* places, size_t room, uint32_t* vertices) {
    return onceCpp(index, count, restart, range, places, room, vertices);
}
size_t primitives(Primitive kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out) { return primitivesCpp(kind, index, count, restart, out); }
void keep(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to) { keepCpp(from, channels, count, to); }
#endif

}  // namespace arcturus::engine::cpu::assemble

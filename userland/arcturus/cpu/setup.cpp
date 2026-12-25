// SPDX-License-Identifier: MIT
#include "cpu/setup.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// (rounded after each step, whatever the machine could do in one: setup.rs has the same bits)
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

namespace arcturus::engine::cpu::setup {

namespace {

struct Setup {
    const Draw& d;
    Room* out;

    // clip space to the window: x and y in pixels from the top left, depth, 1 / w
    void window(const float* p, float w[4]) const {
        const float r = 1.0f / p[3];
        w[0] = d.centre[0] + p[0] * r * d.half[0];
        w[1] = d.centre[1] - p[1] * r * d.half[1];
        w[2] = d.near + p[2] * r * d.range;
        w[3] = r;
    }
    float* corner() {
        float* m = out->made + out->madeCount;
        out->madeCount += d.stride;
        return m;
    }

    // false: there is no room for the varyings of what clipping makes of it, and it is not done
    bool primitive(uint32_t number, const uint32_t* corners, uint64_t base);
    void clipped(const float* const p[3], const float* const dist[3], const float* const at[3], uint32_t number);
    // (LINE: half of a line's thin rectangle, which faces as FRONT says; a triangle's facing is its own)
    void triangle(const float w[3][4], const float* const at[3], const float* flat, uint32_t number, bool line, bool facing);
    float biasOf(const Tri& t) const;
    void line(const float a[4], const float b[4], const float* const at[2], const float* flat, uint32_t number, bool front);
    void outline(const float (*w)[4], const float* const* at, uint32_t count, const float* flat, uint32_t number);
    void point(const float* p, float size, const float* at, uint32_t number);
    void cutLine(const float* const p[2], const float* const dist[2], const float* const at[2], uint32_t any, uint32_t number);
};

constexpr uint32_t kSides = 1 | 2 | 4 | 8, kFar = 128;   // of the window; of the guard band

bool Setup::primitive(uint32_t number, const uint32_t* corners, uint64_t base) {
    const float *p[3] = {}, *at[3] = {}, *dist[3] = {};
    uint32_t all = ~0u, any = 0;   // the planes every vertex lies outside of, and those one does
    uint64_t v = 0;
    for (uint32_t k = 0; k < d.sides; k++) {
        v = base + corners[k];
        p[k] = d.position + 4 * v;
        at[k] = d.varyings + v * d.stride;
        dist[k] = d.clips != 0 ? d.distances + 8 * v : nullptr;
        const float x = p[k][0], y = p[k][1], z = p[k][2], w = p[k][3];
        const bool deep = (d.is & Draw::kDepthClamp) == 0;
        uint32_t o = 0;
        // (each asked as "is it inside", so that a NaN is outside)
        if (!(x >= -w)) o |= 1;
        if (!(x <= w)) o |= 2;
        if (!(y >= -w)) o |= 4;
        if (!(y <= w)) o |= 8;
        if (!(z >= 0) && deep) o |= 16;
        if (!(z <= w) && deep) o |= 32;
        if (!(w > 0)) o |= 64;
        if (!(std::fabs(x) <= w * d.guard[0] && std::fabs(y) <= w * d.guard[1])) o |= kFar;
        for (uint32_t c = 0; c < 8 && d.clips != 0; c++) {
            if ((d.clips >> c & 1) && !(dist[k][c] >= 0)) o |= 256u << c;
        }
        all &= o, any |= o;
    }
    if (d.sides == 1) {
        // a point is there while its centre is in front of the eye and between the depths, however far it reaches
        if ((any & ~(kSides | kFar)) == 0) point(p[0], d.sizes != nullptr ? d.sizes[v] : 1.0f, at[0], number);
        return true;
    }
    if ((all & ~kFar) != 0) return true;
    if ((any & ~kSides) != 0 && out->madeRoom - out->madeCount < kMostCorners * d.stride) return false;
    if (d.sides == 2) return cutLine(p, dist, at, any, number), true;
    if ((any & ~kSides) != 0) return clipped(p, dist, at, number), true;
    float w[3][4];
    for (uint32_t k = 0; k < 3; k++) window(p[k], w[k]);
    if (d.is & Draw::kOutlined) outline(w, at, 3, at[0], number);
    else triangle(w, at, at[0], number, false, true);
    return true;
}

// a line, cut where it leaves what can be seen: its two ends' shares, then a thin rectangle
void Setup::cutLine(const float* const p[2], const float* const dist[2], const float* const at[2], uint32_t any, uint32_t number) {
    float ends[2] = {0, 1};
    bool seen = true;
    auto cut = [&](float a, float b) {          // the values at the ends of what must be 0 or more
        if (a >= 0 && b >= 0) return;
        if (!(a >= 0) && !(b >= 0)) { seen = false; return; }
        const float s = a / (a - b);
        if (a < 0) ends[0] = std::max(ends[0], s);
        else ends[1] = std::min(ends[1], s);
    };
    if ((any & ~kSides) != 0) {
        if ((d.is & Draw::kDepthClamp) == 0) cut(p[0][2], p[1][2]), cut(p[0][3] - p[0][2], p[1][3] - p[1][2]);
        cut(p[0][3] - 1e-6f, p[1][3] - 1e-6f);
        for (uint32_t c = 0; c < 2; c++) {
            cut(p[0][3] * d.guard[c] - p[0][c], p[1][3] * d.guard[c] - p[1][c]);
            cut(p[0][3] * d.guard[c] + p[0][c], p[1][3] * d.guard[c] + p[1][c]);
        }
        for (uint32_t c = 0; c < 8; c++) {
            if (d.clips >> c & 1) cut(dist[0][c], dist[1][c]);
        }
        if (!seen || !(ends[0] < ends[1])) return;
    }
    float w[2][4];
    const float* from[2] = {at[0], at[1]};
    for (uint32_t e = 0; e < 2; e++) {
        if (ends[0] == 0 && ends[1] == 1) {
            window(p[e], w[e]);
            continue;
        }
        float q[4];
        for (uint32_t c = 0; c < 4; c++) q[c] = p[0][c] + (p[1][c] - p[0][c]) * ends[e];
        float* m = corner();
        for (uint32_t c = 0; c < d.stride; c++) m[c] = at[0][c] + (at[1][c] - at[0][c]) * ends[e];
        from[e] = m;
        window(q, w[e]);
    }
    line(w[0], w[1], from, at[0], number, true);
}

// a triangle that leaves the depth range, the guard band or a clip distance: cut plane by plane, and the polygon that is
// left as a fan. A vertex made on the way is a mix of the three, kept as how much of each.
void Setup::clipped(const float* const p[3], const float* const dist[3], const float* const at[3], uint32_t number) {
    struct Corner {
        float share[3];
    };
    Corner poly[2][kMostCorners] = {{{{1, 0, 0}}, {{0, 1, 0}}, {{0, 0, 1}}}};
    uint32_t count = 3, now = 0;
    float value[3];
    auto against = [&] {
        if (count == 0 || (value[0] >= 0 && value[1] >= 0 && value[2] >= 0)) return;
        const Corner* in = poly[now];
        Corner* to = poly[now ^= 1];
        uint32_t made = 0;
        auto of = [&](const Corner& c) { return c.share[0] * value[0] + c.share[1] * value[1] + c.share[2] * value[2]; };
        // (a plane leaves a polygon once and comes back once. Along an edge that lies in the plane rounding may have it do so
        // oftener, and what there is no room for is then narrower than a step of a pixel)
        auto keep = [&](const Corner& c) {
            if (made < kMostCorners) to[made++] = c;
        };
        for (uint32_t i = 0; i < count; i++) {
            const Corner &a = in[i], &b = in[(i + 1) % count];
            const float va = of(a), vb = of(b);
            const bool ina = va >= 0, inb = vb >= 0;
            if (ina) keep(a);
            if (ina != inb) {
                // (from the inside end always, so that the neighbour across the edge makes the same vertex)
                const Corner &s = ina ? a : b, &e = ina ? b : a;
                const float vs = ina ? va : vb, ve = ina ? vb : va, u = vs / (vs - ve);
                Corner c;
                for (uint32_t k = 0; k < 3; k++) c.share[k] = s.share[k] + (e.share[k] - s.share[k]) * u;
                keep(c);
            }
        }
        count = made;
    };
    auto plane = [&](auto f) {
        for (uint32_t k = 0; k < 3; k++) value[k] = f(p[k]);
        against();
    };
    plane([](const float* q) { return q[3] - 1e-6f; });
    if ((d.is & Draw::kDepthClamp) == 0) {
        plane([](const float* q) { return q[2]; });
        plane([](const float* q) { return q[3] - q[2]; });
    }
    for (uint32_t c = 0; c < 2; c++) {
        plane([&](const float* q) { return q[3] * d.guard[c] - q[c]; });
        plane([&](const float* q) { return q[3] * d.guard[c] + q[c]; });
    }
    for (uint32_t c = 0; c < 8; c++) {
        if ((d.clips >> c & 1) == 0) continue;
        for (uint32_t k = 0; k < 3; k++) value[k] = dist[k][c];
        against();
    }
    if (count < 3) return;
    float w[kMostCorners][4];
    const float* from[kMostCorners];
    for (uint32_t i = 0; i < count; i++) {
        const float* s = poly[now][i].share;
        const float* same = nullptr;
        for (uint32_t k = 0; k < 3; k++) {
            if (s[k] == 1.0f) same = at[k];
        }
        float q[4];
        for (uint32_t c = 0; c < 4; c++) q[c] = p[0][c] * s[0] + p[1][c] * s[1] + p[2][c] * s[2];
        window(q, w[i]);
        if (same == nullptr) {
            float* m = corner();
            for (uint32_t c = 0; c < d.stride; c++) m[c] = at[0][c] * s[0] + at[1][c] * s[1] + at[2][c] * s[2];
            same = m;
        }
        from[i] = same;
    }
    if (d.is & Draw::kOutlined) return outline(w, from, count, at[0], number);
    for (uint32_t i = 1; i + 1 < count; i++) {
        float t[3][4];
        memcpy(t[0], w[0], sizeof t[0]), memcpy(t[1], w[i], sizeof t[1]), memcpy(t[2], w[i + 1], sizeof t[2]);
        const float* const a[3] = {from[0], from[i], from[i + 1]};
        triangle(t, a, at[0], number, false, true);
    }
}

// what the draw's depth bias comes to over T (render.hpp: DepthBias): the constant's step is that of a 32-bit float as large
// as the triangle's largest depth, the last of its 23 bits
float Setup::biasOf(const Tri& t) const {
    const float d1 = t.z[1] - t.z[0], d2 = t.z[2] - t.z[0];
    const float slope = std::max(std::fabs(d1 * t.l1x + d2 * t.l2x), std::fabs(d1 * t.l1y + d2 * t.l2y));
    const float most = std::max(std::max(std::fabs(t.z[0]), std::fabs(t.z[1])), std::fabs(t.z[2]));
    const float step = std::isinf(most) ? most : std::ldexp(1.0f, (most > 0 ? std::max(std::ilogb(most), -126) : -126) - 23);
    const float by = d.bias[0] * step + d.bias[1] * slope;
    return d.bias[2] > 0 ? std::min(by, d.bias[2]) : d.bias[2] < 0 ? std::max(by, d.bias[2]) : by;
}

// the edges of a polygon of COUNT corners, a triangle or what clipping left of one, each a line; the polygon's facing
// and its depth bias are theirs
void Setup::outline(const float (*w)[4], const float* const* at, uint32_t count, const float* flat, uint32_t number) {
    double area = 0, best = 0;
    Tri t{};
    for (uint32_t i = 1; i + 1 < count; i++) {
        const double x1 = w[i][0] - w[0][0], y1 = w[i][1] - w[0][1], x2 = w[i + 1][0] - w[0][0], y2 = w[i + 1][1] - w[0][1], twice = x1 * y2 - y1 * x2;
        area += twice;
        if (std::fabs(twice) > std::fabs(best)) {
            // (the plane of the depths, from the widest of its triangles)
            best = twice;
            t.l1x = float(y2 / twice), t.l1y = float(-x2 / twice), t.l2x = float(-y1 / twice), t.l2y = float(x1 / twice);
            t.z[0] = w[0][2], t.z[1] = w[i][2], t.z[2] = w[i + 1][2];
        }
    }
    if (area == 0 || best == 0) return;
    const bool front = (area > 0) == ((d.is & Draw::kCounterClockwise) == 0);
    if ((d.cull == 1 && front) || (d.cull == 2 && !front)) return;
    const float by = d.bias[0] != 0 || d.bias[1] != 0 ? biasOf(t) : 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t j = (i + 1) % count;
        float a[4], b[4];
        memcpy(a, w[i], sizeof a), memcpy(b, w[j], sizeof b);
        a[2] += by, b[2] += by;
        const float* const ends[2] = {at[i], at[j]};
        line(a, b, ends, flat, number, front);
    }
}

void Setup::triangle(const float w[3][4], const float* const at[3], const float* flat, uint32_t number, bool line, bool facing) {
    int64_t x[3], y[3];
    for (uint32_t k = 0; k < 3; k++) {
        if (!(std::fabs(w[k][0]) <= 2 * kGuard + 65536 && std::fabs(w[k][1]) <= 2 * kGuard + 65536)) return;
        x[k] = llrintf(w[k][0] * float(kSub)), y[k] = llrintf(w[k][1] * float(kSub));
    }
    // (y runs down: a positive area is clockwise as the eye sees it)
    const int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    if (area == 0) return;
    const bool front = line ? facing : (area > 0) == ((d.is & Draw::kCounterClockwise) == 0);
    if (!line && ((d.cull == 1 && front) || (d.cull == 2 && !front))) return;
    // the pixels whose centres the bounds can hold (a sample may lie half a pixel off its centre)
    const int64_t lx = std::min({x[0], x[1], x[2]}), hx = std::max({x[0], x[1], x[2]}), ly = std::min({y[0], y[1], y[2]}), hy = std::max({y[0], y[1], y[2]});
    Tri t;
    t.x0 = std::max(d.seen[0], int32_t(lx >> 8)), t.y0 = std::max(d.seen[1], int32_t(ly >> 8));
    t.x1 = std::min(d.seen[2], int32_t(hx >> 8) + 1), t.y1 = std::min(d.seen[3], int32_t(hy >> 8) + 1);
    if (t.x0 >= t.x1 || t.y0 >= t.y1) return;
    const uint32_t order[4] = {0, area > 0 ? 1u : 2u, area > 0 ? 2u : 1u, 0};
    for (uint32_t e = 0; e < 3; e++) {
        const uint32_t i = order[e], j = order[e + 1];
        const int64_t dx = x[j] - x[i], dy = y[j] - y[i];
        t.a[e] = int32_t(-dy), t.b[e] = int32_t(dx);
        const bool mine = dy < 0 || (dy == 0 && dx > 0);   // a left or a top edge: what lies on it is this triangle's
        t.c[e] = -(t.a[e] * x[i] + t.b[e] * y[i]) - (mine ? 0 : 1);
    }
    const double r = double(kSub) / double(area);
    t.l1x = float(double(y[2] - y[0]) * r), t.l1y = float(-double(x[2] - x[0]) * r);
    t.l2x = float(-double(y[1] - y[0]) * r), t.l2y = float(double(x[1] - x[0]) * r);
    t.ox = float(x[0]) / float(kSub), t.oy = float(y[0]) / float(kSub);
    for (uint32_t k = 0; k < 3; k++) t.z[k] = w[k][2], t.w[k] = w[k][3], t.at[k] = at[k];
    if (!line && (d.bias[0] != 0 || d.bias[1] != 0)) {
        const float by = biasOf(t);
        for (float& z : t.z) z += by;
    }
    t.level = t.w[0] == t.w[1] && t.w[0] == t.w[2];
    t.flat = flat;
    t.square = 0;
    t.primitive = number;
    t.front = front;
    out->tris[out->trisCount++] = t;
}

// one pixel wide, measured across the axis it runs along the least: a pixel a column (or a row)
void Setup::line(const float a[4], const float b[4], const float* const at[2], const float* flat, uint32_t number, bool front) {
    const bool flatter = std::fabs(b[0] - a[0]) >= std::fabs(b[1] - a[1]);
    const float ox = flatter ? 0.0f : 0.5f, oy = flatter ? 0.5f : 0.0f;
    const float c[4][4] = {{a[0] - ox, a[1] - oy, a[2], a[3]}, {b[0] - ox, b[1] - oy, b[2], b[3]}, {b[0] + ox, b[1] + oy, b[2], b[3]}, {a[0] + ox, a[1] + oy, a[2], a[3]}};
    float t[3][4];
    memcpy(t[0], c[0], 16), memcpy(t[1], c[1], 16), memcpy(t[2], c[2], 16);
    const float* const one[3] = {at[0], at[1], at[1]};
    triangle(t, one, flat, number, true, front);
    memcpy(t[1], c[2], 16), memcpy(t[2], c[3], 16);
    const float* const other[3] = {at[0], at[1], at[0]};
    triangle(t, other, flat, number, true, front);
}

void Setup::point(const float* p, float size, const float* at, uint32_t number) {
    float w[4];
    window(p, w);
    size = !(size >= 1.0f) ? 1.0f : std::min(size, 511.0f);   // (Metal's largest point; what is no number is the least)
    if (!(std::fabs(w[0]) <= kGuard && std::fabs(w[1]) <= kGuard)) return;
    Tri t{};
    t.ox = w[0] - size / 2, t.oy = w[1] - size / 2;
    t.x0 = std::max(d.seen[0], int32_t(std::floor(t.ox))), t.y0 = std::max(d.seen[1], int32_t(std::floor(t.oy)));
    t.x1 = std::min(d.seen[2], int32_t(std::ceil(t.ox + size))), t.y1 = std::min(d.seen[3], int32_t(std::ceil(t.oy + size)));
    if (t.x0 >= t.x1 || t.y0 >= t.y1) return;
    for (uint32_t k = 0; k < 3; k++) t.z[k] = w[2], t.w[k] = w[3], t.at[k] = at;
    t.flat = at;
    t.square = size;
    t.primitive = number;
    t.front = t.level = true;
    out->tris[out->trisCount++] = t;
}

}  // namespace

uint32_t runCpp(const Draw& draw, uint32_t from, uint32_t to, Room* room) {
    Setup s{draw, room};
    for (; from < to; from++) {
        if (room->trisRoom - room->trisCount < kMostTris) break;
        const uint32_t number = from % draw.each;
        if (!s.primitive(number, draw.primitives + size_t(number) * draw.sides, uint64_t(from / draw.each) * draw.perInstance)) break;
    }
    return from;
}

#ifndef ARCTURUS_ENGINE_RUST
uint32_t run(const Draw& draw, uint32_t from, uint32_t to, Room* room) { return runCpp(draw, from, to, room); }
#endif

}  // namespace arcturus::engine::cpu::setup

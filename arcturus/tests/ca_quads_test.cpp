// The plug-in's look at CoreAnimation's rectangles (metal/ca_quads.c): that one said to cover the target covers it. Its answer
// is held against the triangles drawn here by pixel centres; and that those which do are found, the four of iOS 27's default
// wallpaper as they were read on a phone among them.
#include <cmath>
#include <random>

#include "test.hpp"

#include "metal/ca_quads.c"

namespace {

struct Vertex {
    float position[4];
    float rest[8];
};
static_assert(sizeof(Vertex) == CA_QUADS_STRIDE, "a vertex is 48 bytes");

struct Quad {
    Vertex v[4] = {};
    unsigned index[6] = {0, 1, 2, 0, 2, 3};
    float m[16] = {};
    ca_paths_viewport port;
    double w, h;
    Quad(double W, double H, double x0, double y0, double x1, double y1) : port{0, 0, W, H}, w(W), h(H) {
        m[0] = float(2 / W), m[5] = float(-2 / H), m[12] = -1, m[13] = 1, m[15] = 1;
        const double at[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
        for (int i = 0; i < 4; i++) v[i].position[0] = float(at[i][0]), v[i].position[1] = float(at[i][1]), v[i].position[3] = 1;
    }
    bool covers() const { return ca_quads_covers(reinterpret_cast<const uint8_t*>(v), index, m, &port, w, h) != 0; }
    // every pixel's centre in one of the two triangles or on an edge
    bool drawn() const {
        double p[6][2];
        for (int i = 0; i < 6; i++) {
            const float* q = v[index[i]].position;
            p[i][0] = port.x + (double(q[0]) * m[0] + double(q[1]) * m[4] + m[12] + 1) / 2 * port.w;
            p[i][1] = port.y + (1 - (double(q[0]) * m[1] + double(q[1]) * m[5] + m[13])) / 2 * port.h;
        }
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                bool in = false;
                for (int t = 0; t < 6 && !in; t += 3) {
                    int up = 0, down = 0;
                    double area = 0;
                    for (int k = 0; k < 3; k++) {
                        const double *a = p[t + k], *b = p[t + (k + 1) % 3];
                        const double e = (b[0] - a[0]) * (y + 0.5 - a[1]) - (b[1] - a[1]) * (x + 0.5 - a[0]);
                        up += e >= -1e-3, down += e <= 1e-3, area += a[0] * b[1] - a[1] * b[0];
                    }
                    in = std::fabs(area) > 1e-3 && (up == 3 || down == 3);
                }
                if (!in) return false;
            }
        }
        return true;
    }
};

}  // namespace

TEST(ca_quads_finds_the_wallpapers_fills) {
    Quad q(828, 1792, 0, 0, 828, 1792);
    CHECK(q.covers());
    // the corners in the order of a gradient's, two and two, as a strip has them
    std::swap(q.v[2], q.v[3]);
    CHECK(!q.covers());   // (0 1 2, 0 2 3 of those overlap, and leave a quarter out)
    const unsigned strip[6] = {0, 1, 2, 2, 1, 3};
    memcpy(q.index, strip, sizeof strip);
    CHECK(q.covers());
    // the status bar's gradient, and a picture on its side
    CHECK(!Quad(828, 1792, 0, 0, 828, 200).covers());
    Quad turned(828, 1792, 0, 0, 828, 1792);
    const float at[4][2] = {{-111.8f, 1652}, {1038, 1344}, {820.9f, 533.6f}, {-329, 841.6f}};
    for (int i = 0; i < 4; i++) turned.v[i].position[0] = at[i][0], turned.v[i].position[1] = at[i][1];
    CHECK(!turned.covers());
    // in perspective, behind the near plane, and in a smaller viewport
    Quad deep(828, 1792, 0, 0, 828, 1792);
    deep.m[3] = 1e-4f;
    CHECK(!deep.covers());
    Quad behind(828, 1792, 0, 0, 828, 1792);
    behind.m[14] = -0.5f;
    CHECK(!behind.covers());
    Quad small(828, 1792, 0, 0, 828, 1792);
    small.port.h = 1791;
    CHECK(!small.covers());
    Quad none(828, 1792, 0, 0, 828, 1792);
    none.v[1].position[0] = NAN;
    CHECK(!none.covers());
}

TEST(ca_quads_says_covered_only_where_it_is) {
    std::mt19937 rng(27);
    auto pick = [&](int n) { return int(rng() % unsigned(n)); };
    int covered = 0, drawn = 0;
    for (int i = 0; i < 40000; i++) {
        const double w = 1 + pick(12), h = 1 + pick(12);
        auto near = [&](double at) { return at + (pick(3) == 0 ? (pick(33) - 16) / 16.0 : 0.0); };
        Quad q(w, h, near(0), near(0), near(w), near(h));
        if (pick(4) == 0) {
            for (unsigned& k : q.index) k = unsigned(pick(4));
        }
        if (pick(6) == 0) std::swap(q.v[pick(4)], q.v[pick(4)]);
        if (pick(8) == 0) q.v[pick(4)].position[pick(2)] += float(pick(5) - 2);
        const bool said = q.covers(), is = q.drawn();
        covered += said, drawn += is;
        if (said) CHECK(is);
    }
    CHECK(covered > 2000 && drawn >= covered);
}

TEST(ca_quads_knows_its_programs) {
    CHECK(ca_quads_reads("VfxXh+A3Xhf") && ca_quads_reads("VfxU10Xh+TimgA3Xhf_Isrc") && ca_quads_reads("VfxU11Xh+TmuaA3Xhf_Isrc_Isqr"));
    CHECK(!ca_quads_reads("VfxLlnXh") && !ca_quads_reads("path_blit_vert_lph+path_blit_frag_lph") && !ca_quads_reads("Vfx+A3Xhf") && !ca_quads_reads(nullptr));
}

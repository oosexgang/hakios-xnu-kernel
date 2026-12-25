// SPDX-License-Identifier: MIT
#include "cpu/tile.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <limits>

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::tile {
namespace {

using cover::kAt, cover::kTile, setup::Tri, target::Wash;

typedef float __attribute__((may_alias)) f32;

inline uint32_t bitsOf(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

// the quads of one tile waiting for their fragment stage, and all it works with
class Painter {
public:
    Painter(const Pass& pass, const Room& room) : p_(pass), room_(room) {
        memset(systems_, 0, sizeof systems_);
        memset(outputs_, 0, sizeof outputs_);
        memset(targets_, 0, sizeof targets_);
        LANES systems_[kSysLane][i] = i;
        LANES systems_[kSysLanes][i] = kLanes;
    }
    void tile(uint32_t tx, uint32_t ty, const Item* list, size_t count) {
        x0_ = int32_t(tx * kTile), y0_ = int32_t(ty * kTile);
        if (p_.watched) spent(nullptr, 0);
        uint32_t under = 0;
        const size_t cover_from = p_.shortWays ? covering(list, count, &under) : 0;
        for (size_t i = 0; i < count; i++) {
            const Draw& d = *list[i].draw;
            if (i < cover_from && (d.is & Draw::kOnlyColours) && (d.lands & ~under) == 0) continue;
            if (&d != d_) {
                over();
                take(&d);
            }
            const Tri& t = *list[i].tri;
            if (t.square != 0 || (d.is & Draw::kWashes) == 0 || !washed(t)) cover(t);
        }
        over();
    }

private:
    // The first of the last triangles in LIST that paint this tile over, whole and opaque (a screen's picture over the last
    // one's, a window over the wallpaper); UNDER: the colours they do it to. Nobody need draw there what comes before them.
    // 0: none do.
    size_t covering(const Item* list, size_t count, uint32_t* under) const {
        if (p_.samples != 1) return 0;
        const cover::Rect all{x0_, y0_, std::min<int32_t>(x0_ + int32_t(kTile), int32_t(p_.width)), std::min<int32_t>(y0_ + int32_t(kTile), int32_t(p_.height))};
        // the edges of T that do not have the whole tile on their inner side; 8: it does not reach all of it
        auto open = [&](const Tri& t) {
            return t.square != 0 || t.x0 > all.x0 || t.y0 > all.y0 || t.x1 < all.x1 || t.y1 < all.y1 ? 8u : cover::open(t, all);
        };
        for (size_t i = count; i-- > 1;) {
            const Draw& d = *list[i].draw;
            if (d.hides == 0) continue;
            size_t first = 0;
            const uint32_t mine = open(*list[i].tri);
            if (mine == 0) {
                first = i;
            } else if ((mine == 1 || mine == 2 || mine == 4) && list[i - 1].draw == &d) {
                // the two halves of a layer: the edge between them is one, and what is not inside it for one is for the other
                const uint32_t other = open(*list[i - 1].tri);
                if (other != 1 && other != 2 && other != 4) continue;
                const Tri &s = *list[i].tri, &t = *list[i - 1].tri;
                const uint32_t j = uint32_t(__builtin_ctz(mine)), k = uint32_t(__builtin_ctz(other));
                if (s.a[j] != -t.a[k] || s.b[j] != -t.b[k] || s.c[j] + t.c[k] < -1) continue;
                first = i - 1;
            }
            if (first == 0) continue;
            // (a stage under them that reads what is there, and has to run, would read what was left out)
            bool none = true, reads = false;
            for (size_t n = 0; n < first; n++) {
                const Draw& x = *list[n].draw;
                if ((x.is & Draw::kOnlyColours) && (x.lands & ~d.hides) == 0) continue;
                none = false, reads = reads || (x.is & Draw::kFetches);
            }
            if (!none && reads) continue;
            *under = d.hides;
            return first;
        }
        return 0;
    }
    // what waited of the draw is done, and so is the draw
    void over() {
        flush();
        if (p_.watched && d_ != nullptr) spent(d_->name, shaded_);
        shaded_ = 0;
    }

    void take(const Draw* d) {
        d_ = d;
        batch_ = Batch{};
        batch_.words = d->words, batch_.env = d->env;
        batch_.slots = room_.slots, batch_.scratch = room_.scratch;
        batch_.system = systems_;
        batch_.outputs = outputs_;
        batch_.targets = targets_;
        batch_.bary1 = v_.correct[0], batch_.bary2 = v_.correct[1];
        batch_.line1 = v_.line[0], batch_.line2 = v_.line[1];
        for (uint32_t i = 0; i < 4; i++) batch_.baryDx[i] = v_.right[i], batch_.baryDy[i] = v_.down[i];
        runPreamble(batch_);
        for (Wash& w : wash_) w.made = false;
        ran_ = false;
    }

    // T of one colour, laid over what it covers of this tile; false, and nothing done, when its colour is not one or it is too small
    bool washed(const Tri& t) {
        const cover::Rect r = within(t);
        if (r.empty()) return true;
        if ((r.x1 - r.x0) * (r.y1 - r.y0) < 256) return false;
        for (const uint32_t* v = d_->varyings; v != d_->varyings + d_->varyingCount; v++) {
            const uint32_t a = bitsOf(t.at[0][*v]);
            // (no number, an infinity and -0 do not come out of the plane's equation as they went in)
            if (a != bitsOf(t.at[1][*v]) || a != bitsOf(t.at[2][*v]) || a != bitsOf(t.flat[*v]) || (a & 0x7f800000u) == 0x7f800000u || a == 0x80000000u) return false;
        }
        flush();
        if (!ran_ || d_->varyingCount != 0) {
            for (uint32_t q = 0; q < kQuads; q++) batch_.quads[q] = VaryingSource{t.at[0], t.at[1], t.at[2], t.flat};
            memset(v_.line, 0, sizeof v_.line);
            memset(v_.correct, 0, sizeof v_.correct);
            batch_.active = batch_.covered = ~0u;
            batch_.one = true;
            start(batch_);
            while (cpu::run(batch_)) {}
            ran_ = true;
        }
        for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
            if ((d_->lands >> k & 1) == 0) continue;
            const uint32_t (*color)[kLanes] = &outputs_[kOutColors + 4 * k];
            Wash& w = wash_[k];
            if (!w.made || w.key[0] != color[0][0] || w.key[1] != color[1][0] || w.key[2] != color[2][0] || w.key[3] != color[3][0]) {
                target::mix(p_.color[k], d_->blend[k], color, &w);
            }
        }
        auto lay = [&](int32_t x, int32_t y, int32_t width, int32_t height) {
            for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
                if ((d_->lands >> k & 1) == 0) continue;
                target::wash(p_.color[k], wash_[k], cover::Rect{x, y, x + width, y + height});
            }
        };
        cover::Run runs[kTile];
        if (cover::runs(t, r, runs)) {
            lay(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
            return true;
        }
        for (int32_t y = r.y0; y < r.y1; y++) {
            const cover::Run& run = runs[y - r.y0];
            if (run.from < run.to) lay(run.from, y, run.to - run.from, 1);
        }
        return true;
    }
    // the pixels of this tile T may reach
    cover::Rect within(const Tri& t) const {
        return cover::Rect{std::max(t.x0, x0_), std::max(t.y0, y0_), std::min(t.x1, x0_ + int32_t(kTile)), std::min(t.y1, y0_ + int32_t(kTile))};
    }

    // T's pixels in this tile, eight by four at a time
    void cover(const Tri& t) {
        const cover::Rect r = within(t);
        if (r.empty()) return;
        const uint32_t count = cover::blocks(t, r, p_.samples, blocks_);
        uint32_t left = count;
        if (p_.shortWays && p_.samples == 1) {
            // a block whole: its lanes are rows of pixels. (Two blocks of one triangle share no pixel, so those cut by an
            // edge may wait for the end; what other triangles left waiting may not)
            left = 0;
            for (uint32_t i = 0; i < count; i++) {
                if (blocks_[i].hit[0] != ~0u) {
                    blocks_[left++] = blocks_[i];
                    continue;
                }
                if (q_.count != 0) flush();
                block(t, blocks_[i].x, blocks_[i].y);
            }
        }
        for (uint32_t i = 0; i < left; i++) push(t, blocks_[i]);
    }
    void block(const Tri& t, int32_t bx, int32_t by) {
        for (uint32_t q = 0; q < kQuads; q++) q_.x[q] = bx + int32_t(q & 3) * 2, q_.y[q] = by + int32_t(q >> 2) * 2, q_.tri[q] = &t;
        q_.count = kQuads;
        cover_[0] = ~0u;
        q_.whole = 1;
        flush();
        q_.whole = 0;
    }
    void push(const Tri& t, const cover::Block& b) {
        const uint32_t any = b.hit[0] | b.hit[1] | b.hit[2] | b.hit[3];
        for (uint32_t q = 0; q < kQuads; q++) {
            if ((any >> (4 * q) & 15) == 0) continue;
            const int32_t x = b.x + int32_t(q & 3) * 2, y = b.y + int32_t(q >> 2) * 2;
            // (the same pixels again: what is waiting goes first, or the blend would take both against the old value)
            for (uint32_t k = 0; k < q_.count; k++) {
                if (q_.x[k] == x && q_.y[k] == y) {
                    flush();
                    break;
                }
            }
            q_.x[q_.count] = x, q_.y[q_.count] = y, q_.tri[q_.count] = &t;
            for (uint32_t s = 0; s < p_.samples; s++) cover_[s] |= (b.hit[s] >> (4 * q) & 15) << (4 * q_.count);
            if (++q_.count == kQuads) flush();
        }
    }

    // the lines at SX, SY of each pixel, where they may be from the test of the depth, or are for the stage that runs next
    void lines(float sx, float sy) {
        if (lined_ && lineX_ == sx && lineY_ == sy) return;
        pixels::lines(q_, sx, sy, &v_);
        lined_ = true, lineX_ = sx, lineY_ = sy;
    }
    void depthsAt(float sx, float sy, float* z) { depthsAt(sx, sy, d_->low, d_->high, z); }
    void depthsAt(float sx, float sy, float low, float high, float* z) {
        lines(sx, sy);
        pixels::depths(q_, v_, low, high, z);
    }

    // the depth and the stencil test of sample S at the lanes of MASK: those that pass, and what is written meanwhile
    uint32_t test(uint32_t s, uint32_t mask, const float* z) const {
        return d_->tests.is == 0 ? mask : target::test(p_.depth, p_.stencil, d_->tests, (d_->is & Draw::kKeepsDepth) != 0, q_, p_.samples, s, mask, z);
    }

    void flush() {
        if (q_.count == 0) return;
        const Draw& d = *d_;
        uint32_t cover[4];
        memcpy(cover, cover_, sizeof cover);
        if (d.is & Draw::kEarly) {
            alignas(64) float z[kLanes] = {};
            for (uint32_t s = 0; s < p_.samples; s++) {
                if (cover[s] == 0 || d_->tests.is == 0) continue;
                depthsAt(float(kAt[p_.samples][s][0]) / 16.0f, float(kAt[p_.samples][s][1]) / 16.0f, z);
                cover[s] = test(s, cover[s], z);
            }
            count(cover);
        }
        if ((d.is & Draw::kPerSample) == 0) {
            shade(cover, 0, p_.samples);
        } else {
            for (uint32_t s = 0; s < p_.samples; s++) {
                uint32_t one[4] = {};
                one[s] = cover[s];
                shade(one, s, s + 1);
            }
        }
        q_.count = 0;
        lined_ = false;
        memset(cover_, 0, sizeof cover_);
    }
    void count(const uint32_t* cover) const {
        if (d_->counter == nullptr) return;
        uint64_t seen = 0;
        for (uint32_t s = 0; s < p_.samples; s++) seen += uint32_t(__builtin_popcount(cover[s]));
        if (seen != 0) __atomic_fetch_add(d_->counter, seen, __ATOMIC_RELAXED);
    }

    // the fragment stage once over the waiting quads, for samples FROM to TO, and what it leaves written
    void shade(uint32_t cover[4], uint32_t from, uint32_t to) {
        const Draw& d = *d_;
        uint32_t any = 0;
        for (uint32_t s = from; s < to; s++) any |= cover[s];
        if (any == 0) return;
        shaded_ += uint32_t(__builtin_popcount(any));
        const bool single = to - from == 1 && p_.samples > 1;   // (a stage run once a sample is at that sample)
        const float px = single ? float(kAt[p_.samples][from][0]) / 16.0f : 0.5f, py = single ? float(kAt[p_.samples][from][1]) / 16.0f : 0.5f;
        // the quads with a pixel left run whole: their other lanes are there for the differences
        uint32_t quads = any | (any >> 1 & 0x55555555);
        quads = (quads | (quads >> 2 & 0x33333333)) & 0x11111111;
        const uint32_t active = quads * 15;
        lines(px, py);
        batch_.one = q_.whole != 0;
        // (nothing to correct for, and nobody who asks for 1 / w)
        const bool level = q_.whole != 0 && q_.tri[0]->level != 0 && (d.is & Draw::kMoves) == 0 && !d.reads(kSysFragW);
        if (level) {
            memcpy(v_.correct, v_.line, sizeof v_.correct);
        } else {
            pixels::correct(q_, (d.is & Draw::kMoves) != 0, &v_);
        }
        for (uint32_t q = 0; q < q_.count; q++) {
            const Tri& t = *q_.tri[q];
            batch_.quads[q] = VaryingSource{t.at[0], t.at[1], t.at[2], t.flat};
        }
        if (d.systems != 0) systems(px, py, cover, from, to, any);
        if (d.is & Draw::kFetches) {
            for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
                if (p_.color[k].data == nullptr) continue;
                target::held(p_.color[k], q_, p_.samples, from, inside(active), &targets_[4 * k]);
            }
        }
        batch_.active = active;
        batch_.covered = any;
        start(batch_);
        while (cpu::run(batch_)) {}
        const uint32_t live = ~batch_.killed;
        for (uint32_t s = from; s < to; s++) {
            cover[s] &= live;
            if (d.is & Draw::kWritesMask) {
                uint32_t keep = 0;
                LANES keep |= (outputs_[kOutSampleMask][i] >> s & 1) << i;
                cover[s] &= keep;
            }
            if (d.is & Draw::kToCoverage) {
                // (sample S is one of the round(alpha x samples) drawn; an alpha that is no number draws none)
                const f32* alpha = reinterpret_cast<const f32*>(outputs_[kOutColors + 3]);
                uint32_t keep = 0;
                LANES keep |= uint32_t(alpha[i] * float(p_.samples) >= float(s) + 0.5f) << i;
                cover[s] &= keep;
            }
        }
        for (uint32_t m = d.toOne; m != 0; m &= m - 1) {
            f32* alpha = reinterpret_cast<f32*>(outputs_[kOutColors + 4 * uint32_t(__builtin_ctz(m)) + 3]);
            LANES alpha[i] = 1.0f;
        }
        if ((d.is & Draw::kEarly) == 0) {
            alignas(64) float z[kLanes] = {};
            for (uint32_t s = from; s < to; s++) {
                if (cover[s] == 0 || d_->tests.is == 0) continue;
                if (d.is & Draw::kWritesDepth) {
                    const f32* o = reinterpret_cast<const f32*>(outputs_[kOutDepth]);
                    LANES z[i] = std::min(std::max(o[i], d.low), d.high);
                } else {
                    depthsAt(float(kAt[p_.samples][s][0]) / 16.0f, float(kAt[p_.samples][s][1]) / 16.0f, z);
                }
                cover[s] = test(s, cover[s], z);
            }
            uint32_t seen[4] = {};
            for (uint32_t s = from; s < to; s++) seen[s] = cover[s];
            count(seen);
        }
        for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
            if ((d.lands >> k & 1) == 0) continue;
            for (uint32_t s = from; s < to; s++) {
                if (cover[s] == 0) continue;
                target::lay(p_.color[k], d.blend[k], q_, p_.samples, s, cover[s], &outputs_[kOutColors + 4 * k], (d.is & Draw::kDual) ? &outputs_[kOutDualSource] : nullptr);
            }
        }
    }
    // of the lanes of MASK, those whose pixel the window has: a quad at the edge of an odd window has helpers outside it
    uint32_t inside(uint32_t mask) const {
        uint32_t in = 0;
        for (uint32_t i = 0; i < 4 * q_.count; i++) {
            in |= uint32_t(q_.x[i >> 2] + int32_t(i & 1) < int32_t(p_.width) && q_.y[i >> 2] + int32_t(i >> 1 & 1) < int32_t(p_.height)) << i;
        }
        return mask & in;
    }
    void systems(float px, float py, const uint32_t* cover, uint32_t from, uint32_t to, uint32_t any) {
        const Draw& c = *d_;
        auto floats = [&](System s) { return reinterpret_cast<f32*>(systems_[s]); };
        const uint32_t count = 4 * q_.count;
        if (c.reads(kSysFragX)) for (uint32_t i = 0; i < count; i++) floats(kSysFragX)[i] = float(q_.x[i >> 2] + int32_t(i & 1)) + px;
        if (c.reads(kSysFragY)) for (uint32_t i = 0; i < count; i++) floats(kSysFragY)[i] = float(q_.y[i >> 2] + int32_t(i >> 1 & 1)) + py;
        if (c.reads(kSysFragZ)) {
            const bool past = (c.is & Draw::kPastRange) != 0;
            const float all = std::numeric_limits<float>::infinity();
            depthsAt(px, py, past ? -all : c.low, past ? all : c.high, reinterpret_cast<float*>(systems_[kSysFragZ]));
        }
        if (c.reads(kSysFragW)) memcpy(systems_[kSysFragW], v_.w, sizeof v_.w);
        if (c.reads(kSysFrontFace)) for (uint32_t i = 0; i < count; i++) systems_[kSysFrontFace][i] = q_.tri[i >> 2]->front ? ~0u : 0;
        if (c.reads(kSysPrimitiveId)) for (uint32_t i = 0; i < count; i++) systems_[kSysPrimitiveId][i] = q_.tri[i >> 2]->primitive;
        if (c.reads(kSysSampleId)) LANES systems_[kSysSampleId][i] = from;
        if (c.reads(kSysSampleMaskIn)) {
            LANES {
                uint32_t m = 0;
                for (uint32_t s = from; s < to; s++) m |= (cover[s] >> i & 1) << s;
                systems_[kSysSampleMaskIn][i] = m;
            }
        }
        if (c.reads(kSysHelper)) LANES systems_[kSysHelper][i] = any >> i & 1 ? 0 : ~0u;
        if (c.reads(kSysPointX) || c.reads(kSysPointY)) {
            for (uint32_t i = 0; i < count; i++) {
                const Tri& t = *q_.tri[i >> 2];
                const float side = t.square != 0 ? t.square : 1.0f;
                floats(kSysPointX)[i] = t.square == 0 ? 0 : (float(q_.x[i >> 2] + int32_t(i & 1)) + px - t.ox) / side;
                floats(kSysPointY)[i] = t.square == 0 ? 0 : (float(q_.y[i >> 2] + int32_t(i >> 1 & 1)) + py - t.oy) / side;
            }
        }
        if (c.reads(kSysBaryX)) for (uint32_t i = 0; i < count; i++) floats(kSysBaryX)[i] = 1 - v_.correct[0][i] - v_.correct[1][i];
        if (c.reads(kSysBaryY)) memcpy(systems_[kSysBaryY], v_.correct[0], sizeof v_.correct[0]);
        if (c.reads(kSysBaryZ)) memcpy(systems_[kSysBaryZ], v_.correct[1], sizeof v_.correct[1]);
    }

    const Pass& p_;
    const Room& room_;
    const Draw* d_ = nullptr;
    int32_t x0_ = 0, y0_ = 0;
    uint64_t shaded_ = 0;           // the draw's pixels so far
    pixels::Quads q_ = {};          // what waits; `whole` when all of it is covered too
    pixels::Values v_ = {};
    bool ran_ = false;              // the draw's stage has, for a wash
    bool lined_ = false;            // v_.line is of what waits, at lineX_ and lineY_ of a pixel
    float lineX_ = 0, lineY_ = 0;
    Wash wash_[kMaxColorOutputs];
    uint32_t cover_[4] = {};
    cover::Block blocks_[cover::kMostBlocks] = {};
    Batch batch_;
    alignas(64) uint32_t systems_[kSystemCount][kLanes];
    alignas(64) uint32_t outputs_[kMaxFragmentOutputs][kLanes];
    alignas(64) uint32_t targets_[4 * kMaxColorOutputs][kLanes];
};

}  // namespace

void spent(const char* name, uint64_t shaded) {
    static thread_local uint64_t since = 0;
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
    if (name != nullptr) load::took(name, now - since, shaded);
    since = now;
}

void paintCpp(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room) { Painter(p, room).tile(tx, ty, list, count); }
#ifndef ARCTURUS_ENGINE_RUST
void paint(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room) { paintCpp(p, tx, ty, list, count, room); }
#endif

}  // namespace arcturus::engine::cpu::tile

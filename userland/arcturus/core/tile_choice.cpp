// SPDX-License-Identifier: MIT
#include "core/tile_choice.hpp"

#include <algorithm>

namespace arcturus::engine::tile_choice {
namespace {
constexpr uint32_t kReadingWeight = 8;
constexpr uint32_t kLargeSide = 512;
constexpr uint32_t kFewest = 4;              // draws, for the times to say tiles
constexpr uint32_t kPeakHeld = 24;           // times below it
constexpr uint32_t kProbeEvery = 8;

bool large(const Pass& p) { return p.width >= kLargeSide && p.height >= kLargeSide && !(p.is & Pass::kBothAlways); }
}  // namespace

uint32_t weightCpp(uint32_t draws, uint32_t reading, uint32_t bar) {
    return reading == 0 ? draws : std::max(draws + kReadingWeight * reading, bar);
}

uint32_t barCpp(const Pass& p) {
    if (!large(p) || p.tiles > 64) return p.bar;
    return std::min(p.bar, p.tiles <= 16 ? 10u : 12u);
}

bool mayPromoteCpp(const Pass& p) {
    const uint32_t least = std::min(p.bar, kFewest);
    return p.samples <= 1 && p.last >= least && (p.peak == 0 || p.peak >= least);
}

Way wayCpp(const Pass& p) {
    if (p.is & Pass::kPromoted) return kTiles;
    const uint32_t bar = barCpp(p);
    // By the peak of its like's recent times, not the last: an animation's heavy passes come between light ones of the same
    // place, and judged by the last time passes of 80 to 92 draws went into memory (4.42 s of the GPU for a tour's 2.98).
    // And a light pass is most of CoreAnimation's: recording each of its draws twice was 7.5 us a draw.
    if (p.peak != 0 && (large(p) ? p.peak <= 1 : p.peak < bar / 2)) return kLight;
    // (the home screen's main pass, some 100 draws every frame, was recorded twice for the one recording taken: one
    // that comes out light after all is drawn in tiles this once)
    if (p.is & Pass::kBothAlways) return kBoth;
    if (p.last >= bar) return kTiles;
    // (not a large target's: an application opening has passes of 2 to 13 draws grow to 25 and to 109 from one frame to the
    // next, and held to memory by their like they took 18 to 20 ms. A few draws recorded twice are some 40 us)
    if (p.peak != 0 && p.peak < bar && !large(p)) return kHeld;
    return kBoth;
}

bool tilesCpp(const Pass& p, uint32_t weight) { return weight >= barCpp(p) || p.samples > 1 || (p.is & Pass::kPromoted) != 0; }

uint64_t likeKeyCpp(uint64_t kind, uint32_t ordinal, uint32_t weight) {
    const uint64_t tier = weight <= 2 ? 0 : weight < 12 ? 1 : weight < 36 ? 2 : 3;
    return (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 10 | tier << 8 | 0xa5)) | 1;
}

bool verdictCpp(Times& t) {
    // (two times in memory first; asked counts from there, so that a time that comes late never has the first try skipped)
    if (t.runs[0] < 2) return false;
    t.asked++;
    const bool heavy = t.us[0] >= kHeavyUs;
    if (t.runs[1] == 0) return heavy && t.asked % kProbeEvery == 1;
    const bool better = t.us[1] < (heavy ? 0.95 : 0.85) * t.us[0];
    return t.asked % kRetryEvery == 0 ? !better && heavy : better;
}

bool prefersTilesCpp(Times& t) {
    t.asked++;
    // (memory first: a kind of pass seen once may not come again, and tiles untried are the dearer gamble -- 5 ms against
    // 0.13 for a light one)
    if (t.runs[0] == 0) return false;
    if (t.runs[1] == 0) return true;
    const bool better = t.us[1] < t.us[0];
    // (the other way again every 16th time, or every 64th when it is dearer by half)
    const double ratio = better ? t.us[0] / t.us[1] : t.us[1] / t.us[0];
    return t.asked % (ratio > 1.5 ? 64 : 16) == 0 ? !better : better;
}

void timedCpp(Times& t, bool tiles, double us) {
#pragma STDC FP_CONTRACT OFF        // (the Rust has no fused multiply either: the same average to the bit)
    if (!(us > 0)) return;
    double& average = t.us[tiles];
    // (a time under half the average takes its place: what a pass costs has a floor and its odd times lie above it -- the
    // wallpaper's 11 draws into 832x1856 took 173 ms their one time in tiles, against 10.5 in memory, and at a quarter's
    // weight the next times would have kept them in memory for good, every app opened)
    average = t.runs[tiles]++ == 0 || us < 0.5 * average ? us : 0.75 * average + 0.25 * us;
}

void weighedCpp(Peak& p, uint32_t weight) {
    // (held through brief pauses, between the Control Center and a folder or an app)
    if (weight >= p.weight || ++p.below >= kPeakHeld) p = {weight, 0};
}

void touchedCpp(Touched& t, uint32_t colors) {
    t.times++;
    for (uint32_t i = 0; i < kColors; i++) {
        if ((colors >> i) & 1) t.at[i] = t.times;
    }
}

uint32_t likelyCpp(const Touched& t) {
    if (t.times == 0) return ~0u;
    uint32_t colors = 0;
    for (uint32_t i = 0; i < kColors; i++) {
        if (t.at[i] != 0 && t.times - t.at[i] < kLikelyTimes) colors |= 1u << i;
    }
    return colors;
}

Share shareCpp(const Touched& t, const Colors& c, bool keepDead) {
    const uint32_t dead = keepDead || t.times == 0 ? 0 : c.attached & c.dropped & ~(t.everRead | c.fetched | 1u);
    return {(likelyCpp(t) | c.cleared | c.needed) & ~dead, dead};
}

}  // namespace arcturus::engine::tile_choice

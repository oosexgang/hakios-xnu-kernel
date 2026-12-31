// Whether a pass is drawn in tiles, inside the GPU's own memory, or straight into the memory its attachments lie in: from how
// many draws it has, how many its like had (the pass at the same place of a command buffer, into the same kind of target)
// and what the GPU took for that. The C++ is in tile_choice.cpp, the Rust in rust/src/tile_choice.rs.
//
// Tiles cost a load and a store of everything, whatever is drawn; memory costs each draw its reads and writes of the target.
// So a pass of many draws goes in tiles, and one of few does not. A pass opens before its draws are known, and either way
// is recorded in packets of its own: one nothing is known of is recorded both ways, and the way taken as it closes.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace arcturus::engine::tile_choice {

constexpr double kHeavyUs = 2000;        // in memory, on average: heavy enough for tiles to be tried
constexpr uint32_t kRetryEvery = 32;     // times, and the dearer way is tried again

// a pass as it opens, and its like
struct Pass {
    enum Is : uint32_t {
        kBothAlways = 1,   // (recorded both ways whatever its like was: CommandBuffer::kGmemAlwaysDual)
        kPromoted = 2,     // (its like's times say tiles: verdict())
    };
    uint32_t bar;               // CommandBuffer::setGmemMinDraws: the weight from which a pass into any target goes in tiles
    uint32_t tiles, samples;    // the plan's
    uint32_t width, height;     // its first colour attachment's, 0 without one
    uint32_t peak, last;        // what its like weighed: the most of late, and the last time; 0 where there was none
    uint32_t is;
};

enum Way : uint32_t {
    kLight,        // into memory: its like was light every time of late
    kHeld,         // into memory: its like came near the bar and never over it
    kTiles,        // in tiles alone
    kBoth,         // recorded both ways
};

// the GPU's times of a pass's like: [0] in memory, [1] in tiles
struct Times {
    double us[2] = {0, 0};          // an average, the latest counting for a quarter
    uint32_t runs[2] = {0, 0};
    uint32_t asked = 0, pad = 0;    // how often verdict() or prefersTiles() was
};

// the most a pass's like weighed of late, and how many times it has been below that since
struct Peak {
    uint32_t weight = 0, below = 0;
};

// Which of its colour attachments a pass's like touched, a bit each: the tiles' memory is shared among those alone, and the
// fewer they are the larger a tile is (CoreAnimation's main pass in 38 tiles, not 56)
constexpr uint32_t kColors = 8;
constexpr uint32_t kLikelyTimes = 8;
struct Touched {
    uint32_t times = 0;             // how often noted
    uint32_t at[kColors] = {};      // the count at the last time each was touched, 0: never
    uint32_t everRead = 0;          // those a draw of it has ever read: one never read and never stored is drawn for nothing
};

// a pass's colour attachments as it opens, a bit each
struct Colors {
    uint32_t attached, cleared;
    uint32_t dropped;               // neither stored nor resolved as the pass ends
    uint32_t fetched, needed;       // by its first draw: read, and read or written
};

struct Share {
    uint32_t likely;                // those that get a place in the tiles
    uint32_t dead;                  // those that get none for being drawn for nothing (GmemPlan::dead)
};

// What a pass weighs: its draws, and 8 more for each that reads its attachments. In memory such a draw waits for the
// colour cache's flush and reads the target back, in a tile it reads the tile. And with any such draw it weighs the bar at
// least: the wallpaper drawn again into its 896x1856 texture as an app opened -- 9 draws, 2 of them such -- took 293 ms in
// memory, a frame of a third of a second.
uint32_t weightCpp(uint32_t draws, uint32_t reading, uint32_t bar);
// The weight from which THIS pass is worth its tiles. A target of 512x512 or more has a lower bar than the small ones:
// a pass of 22 to 25 draws over the whole screen took 18 to 20 ms in memory, where 93 draws in tiles take 4. Up to 64 tiles
// and not 38: a pass is planned among all its attachments until its like has been seen in tiles.
uint32_t barCpp(const Pass& p);
// Whether the times of its like may put it in tiles below the bar (kPromoted): not a pass of next to no draws
bool mayPromoteCpp(const Pass& p);
Way wayCpp(const Pass& p);
// ...and as one recorded both ways closes, WEIGHT known: tiles, or memory
bool tilesCpp(const Pass& p, uint32_t weight);
// The key of the times of a pass's like: its kind of target, its place among those, and which of four classes its weight is
// in, so that what a heavy pass took does not put a light one of the same place in tiles
uint64_t likeKeyCpp(uint64_t kind, uint32_t ordinal, uint32_t weight);
// Whether the times say tiles, whatever it weighs; now and then the other way is tried again, what a pass costs drifting
bool verdictCpp(Times& t);
// ...the same with no bar to go by, the times alone (CommandBuffer::setGmemTuned without setGmemMinDraws)
bool prefersTilesCpp(Times& t);
void timedCpp(Times& t, bool tiles, double us);
void weighedCpp(Peak& p, uint32_t weight);
void touchedCpp(Touched& t, uint32_t colors);
// Those touched in any of its last kLikelyTimes times; all of them (~0) when it has not been seen yet
uint32_t likelyCpp(const Touched& t);
// Who shares the tiles' memory: what its like touched, what is cleared and what the first draw needs. All but attachment 0
// may be left out as dead, though not on a first sight, nor with KEEPDEAD (CommandBuffer::kGmemKeepDead)
Share shareCpp(const Touched& t, const Colors& c, bool keepDead);
#ifdef ARCTURUS_ENGINE_RUST
void touchedRust(Touched& t, uint32_t colors);
uint32_t likelyRust(const Touched& t);
Share shareRust(const Touched& t, const Colors& c, bool keepDead);
uint32_t weightRust(uint32_t draws, uint32_t reading, uint32_t bar);
uint32_t barRust(const Pass& p);
bool mayPromoteRust(const Pass& p);
Way wayRust(const Pass& p);
bool tilesRust(const Pass& p, uint32_t weight);
uint64_t likeKeyRust(uint64_t kind, uint32_t ordinal, uint32_t weight);
bool verdictRust(Times& t);
bool prefersTilesRust(Times& t);
void timedRust(Times& t, bool tiles, double us);
void weighedRust(Peak& p, uint32_t weight);
#define ARCTURUS_TILE_CHOICE(name) name##Rust
#else
#define ARCTURUS_TILE_CHOICE(name) name##Cpp
#endif
inline uint32_t weight(uint32_t draws, uint32_t reading, uint32_t bar) { return ARCTURUS_TILE_CHOICE(weight)(draws, reading, bar); }
inline bool mayPromote(const Pass& p) { return ARCTURUS_TILE_CHOICE(mayPromote)(p); }
inline Way way(const Pass& p) { return ARCTURUS_TILE_CHOICE(way)(p); }
inline bool tiles(const Pass& p, uint32_t weight) { return ARCTURUS_TILE_CHOICE(tiles)(p, weight); }
inline uint64_t likeKey(uint64_t kind, uint32_t ordinal, uint32_t weight) { return ARCTURUS_TILE_CHOICE(likeKey)(kind, ordinal, weight); }
inline bool verdict(Times& t) { return ARCTURUS_TILE_CHOICE(verdict)(t); }
inline bool prefersTiles(Times& t) { return ARCTURUS_TILE_CHOICE(prefersTiles)(t); }
inline void timed(Times& t, bool inTiles, double us) { ARCTURUS_TILE_CHOICE(timed)(t, inTiles, us); }
inline void weighed(Peak& p, uint32_t weight) { ARCTURUS_TILE_CHOICE(weighed)(p, weight); }
inline void touched(Touched& t, uint32_t colors) { ARCTURUS_TILE_CHOICE(touched)(t, colors); }
inline uint32_t likely(const Touched& t) { return ARCTURUS_TILE_CHOICE(likely)(t); }
inline Share share(const Touched& t, const Colors& c, bool keepDead) { return ARCTURUS_TILE_CHOICE(share)(t, c, keepDead); }
#undef ARCTURUS_TILE_CHOICE

}  // namespace arcturus::engine::tile_choice

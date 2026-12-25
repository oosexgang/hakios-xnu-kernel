// What a command buffer of the processor's queue records, and how it is run: draws in tiles, clears, copies, dispatches.
//
// SPDX-License-Identifier: MIT
//
// A pass is run in two steps. First each draw's vertices, in batches of 32 on every worker, clipped and set up as
// triangles, each listed in the tiles of 64 x 64 pixels it reaches. Then the tiles, each by one worker, its triangles in
// the order they were drawn (cpu/tile.hpp): coverage in blocks of 8 x 4 pixels (32 lanes), the depth and stencil tests, the
// fragment stage over eight quads at a time, the blend. Two tiles share no pixel, so nothing is locked.
//
// Positions are snapped to 1/256 of a pixel and the edges are whole numbers, so two triangles that share an edge cover
// each pixel along it once. Rules not Metal's own are its neighbours': a sample on an edge belongs to the triangle whose
// top or left edge that is; the first vertex provokes.
#include <mutex>
#include <numeric>
#include <set>
#include <string>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/compute.hpp"
#include "cpu/assemble.hpp"
#include "cpu/attributes.hpp"
#include "cpu/cpu.hpp"
#include "cpu/blend.hpp"
#include "cpu/blit.hpp"
#include "cpu/cover.hpp"
#include "cpu/depth.hpp"
#include "cpu/setup.hpp"
#include "cpu/target.hpp"
#include "cpu/tile.hpp"
#include "core/job_checks.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"
#include "core/texel.hpp"

namespace arcturus::engine::cpu {

namespace {

using target::Target;

#define LANES for (uint32_t i = 0; i < kLanes; i++)

using cover::kTile;
constexpr uint32_t kAttributeLanes = 4 * kMaxVertexAttributes;
constexpr uint32_t kVaryingWords = 4 * kMaxVaryings;

using refusal::n;
using refusal::refuse;
inline uint32_t bitsOf(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

// memory of one thread that only grows: a register file, a group's memory, outputs. What was in it is not kept.
template <typename T>
class Room {
public:
    ~Room() { free(at_); }
    T* take(size_t count) {
        if (count > room_) {
            free(at_);
            room_ = count + count / 2;
            at_ = static_cast<T*>(aligned_alloc(64, (room_ * sizeof(T) + 63) / 64 * 64));
            if (at_ == nullptr) abort();
        }
        return at_;
    }

private:
    T* at_ = nullptr;
    size_t room_ = 0;
};

// a program as the jobs keep it, and what it asks for
struct Code {
    std::vector<uint32_t> words;
    uint64_t systems = 0;       // kSystem's values it reads
    bool moves = false;         // a varying read away from the pixel's centre (kVaryingAt)
    bool crosses = false;       // lanes that look at each other: a batch is one group's alone
    bool steady = false;        // worked out of constants, uniforms and varyings alone: where those do not change, nor does it
    std::vector<uint32_t> varyings;   // the words of a vertex it reads (kVarying), each once; filled for a steady one
    uint32_t reach = 0;         // the words of a vertex it reads lie before this one
    uint32_t as = 0;            // runsAs()
    const ProgramHeader& header() const { return headerOf(words.data()); }
    bool reads(System s) const { return systems >> s & 1; }
};
static_assert(kSystemCount <= 64);

std::shared_ptr<const Code> readCode(const Kernel& k) {
    auto c = std::make_shared<Code>();
    c->words.assign(k.words, k.words + k.numWords);
    const uint32_t end = c->header().constantAt;
    c->steady = true;
    c->as = runsAs(c->words.data());
    for (uint32_t at = kHeaderWords; at < end; at += c->words[at] >> 16) {
        const uint32_t op = c->words[at] & 0xffff;
        if (op == kSystem) c->systems |= uint64_t(1) << c->words[at + 2];
        if (op == kVaryingAt) c->moves = true;
        if (op >= kVoteAny && op <= kReduce) c->crosses = true;
        const bool plain = op <= kSext16 || op == kIf || op == kElse || op == kEndIf || op == kEnd || op == kLoadUboConst || op == kLoadUbo || op == kLoadConstData || op == kOutput;
        if (op == kVarying || op == kVaryingAt) c->reach = std::max(c->reach, c->words[at + 2] + 1);
        if (op == kVarying) c->varyings.push_back(c->words[at + 2]);
        else if (!plain) c->steady = false;
    }
    std::sort(c->varyings.begin(), c->varyings.end());
    c->varyings.erase(std::unique(c->varyings.begin(), c->varyings.end()), c->varyings.end());
    return c;
}

// --- what a stage reads, taken off the bindings ------------------------------------------------------------------------------

const char* nameOf(const Kernel& k) { return k.name != nullptr ? k.name : "a stage"; }

bool bindBuffers(const Kernel& k, const Bindings& b, Environment* env, std::string* why) {
    auto view = [&](uint32_t slot, BufferView* out) {
        *out = BufferView{};
        if (slot >= b.buffers.size() || b.buffers[slot].buffer == nullptr) return true;   // (reads zeros, writes nothing)
        const Binding& x = b.buffers[slot];
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, std::string(nameOf(k)) + ": buffer " + n(slot) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        *out = BufferView{static_cast<uint8_t*>(x.buffer->contents()) + x.offset, x.buffer->length() - x.offset};
        return true;
    };
    if (k.numUbos > 32 || k.numSsbos > 32) return refuse(why, std::string(nameOf(k)) + " names a buffer past 31");
    for (uint32_t i = 0; i < k.numUbos; i++) {
        if (b.threadgroupBasesUbo != 0 && i == b.threadgroupBasesUbo - 1) continue;   // (pointed at when the work runs: Environment is copied)
        if (!view(i, &env->ubos[i])) return false;
    }
    for (uint32_t i = 0; i < k.numSsbos; i++) {
        if (!view(i, &env->ssbos[i])) return false;
    }
    return true;
}

// NULLS: a slot with nothing bound reads the null texture (zeros), as a draw's does
bool bindTextures(const Kernel& k, const Bindings& b, bool nulls, Environment* env, std::string* why) {
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        const KernelTexture& t = k.textures[i];
        const Texture* x = nullptr;
        if (!check::texture(k, i, b, nulls, &x, why)) return false;
        if (x == nullptr) continue;
        if (!formatServed(x->format())) {
            return refuse(why, std::string(nameOf(k)) + " reads texture " + n(i) + ", a " + x->info().name + ": the processor has no decoder for it");
        }
        if (t.kind == kTexImage && t.levelOf != 0) {
            if (t.level != 0xff && t.level < x->levels()) env->textures[i] = levelViewOf(*x, t.level);
            continue;                                            // (past the last level: the hole)
        }
        env->textures[i] = viewOf(*x);
    }
    SamplerDesc unbound;
    unbound.sAddress = unbound.tAddress = unbound.rAddress = 2;   // (all-zero words on the other executor: nearest, repeat)
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if ((k.samplerMask >> i & 1) == 0) continue;
        env->samplers[i] = i < b.samplers.size() && b.samplers[i] != nullptr ? b.samplers[i]->desc : unbound;
    }
    return true;
}

// --- a pass's targets -----------------------------------------------------------------------------------------------------------

Target targetOf(const Texture& t, uint32_t level, uint32_t slice) {
    const TextureLevel l = t.level(level);
    Target r;
    if (t.contents() == nullptr) return r;
    r.data = static_cast<uint8_t*>(t.contents()) + l.offset + slice * t.sliceBytes();
    r.pitch = t.samples() > 1 ? t.bytesPerRow() : l.pitch;
    r.format = t.format();
    r.bpp = t.info().bytesPerPixel;
    r.width = l.width, r.height = l.height;
    r.range = rangeOf(r.format);
    r.bytes = bytesOf(r.format);
    return r;
}

// every pixel of WIDTH x HEIGHT one value of BPP bytes
void fillRect(uint8_t* data, uint64_t pitch, uint32_t width, uint32_t height, const uint8_t* value, uint32_t bpp) {
    const uint64_t row = uint64_t(width) * bpp;
    if (row == 0 || height == 0) return;
    constexpr uint64_t kShare = 1 << 18;   // (bytes worth a worker's while)
    const uint32_t rows = uint32_t(std::max<uint64_t>(1, kShare / row)), parts = (height + rows - 1) / rows;
    parallel(parts, [&](uint32_t part, uint32_t) {
        const uint32_t from = part * rows, to = std::min(height, from + rows);
        uint8_t* first = data + from * pitch;
        uint64_t have = bpp;
        memcpy(first, value, bpp);
        while (have < row) {
            const uint64_t more = std::min(have, row - have);
            memcpy(first + have, first, more);
            have += more;
        }
        for (uint32_t y = from + 1; y < to; y++) memcpy(data + y * pitch, first, row);
    });
}

void clearColor(const Target& t, uint32_t samples, const double c[4]) {
    uint32_t in[4][kLanes] = {};
    for (uint32_t k = 0; k < 4; k++) {
        if (t.range != ColorRange::kInteger) in[k][0] = bitsOf(float(c[k]));
        else in[k][0] = c[k] < 0 ? uint32_t(int32_t(std::max(c[k], -2147483648.0))) : uint32_t(std::min(c[k], 4294967295.0));
    }
    uint8_t value[16] = {};
    const uint64_t at[kLanes] = {};
    encodeTexels(t.format, value, at, 1, in);
    fillRect(t.data, t.pitch, t.width * samples, t.height, value, t.bpp);
}

// --- pixel for pixel, scaled and turned copies ------------------------------------------------------------------------------------

using blit::Blit;

// HEIGHT rows of so many bytes, RUN given the first of some and the last, as many as are worth a worker's while
void runRows(uint32_t height, uint64_t rowBytes, const std::function<void(uint32_t, uint32_t)>& run) {
    const uint32_t rows = uint32_t(std::max<uint64_t>(1, (1 << 17) / std::max<uint64_t>(rowBytes, 1))), parts = (height + rows - 1) / rows;
    parallel(parts, [&](uint32_t part, uint32_t) { run(part * rows, std::min(height, (part + 1) * rows)); });
}
void runBlit(const Blit& b) {
    // (a pixel read as four and filtered counts as four)
    runRows(b.height, uint64_t(b.width) * b.bpp * (b.way == blit::Way::kLinear ? 4 : b.samples), [&](uint32_t first, uint32_t last) { blit::rows(b, first, last); });
}

// --- a dispatch ---------------------------------------------------------------------------------------------------------------------

struct Dispatch {
    std::shared_ptr<const Code> code;
    Environment env;
    uint32_t groups[3] = {}, local[3] = {}, sharedBytes = 0, basesUbo = 0;
    const uint8_t* indirect = nullptr;

    void run();
};

struct ComputeRoom {
    Room<uint32_t> slots, systems;
    Room<uint8_t> scratch, shared;
    Room<Batch> batches;
};
ComputeRoom& computeRoom() {
    static thread_local ComputeRoom r;
    return r;
}

void Dispatch::run() {
    if (indirect != nullptr) memcpy(groups, indirect, sizeof groups);
    if (groups[0] == 0 || groups[1] == 0 || groups[2] == 0) return;
    if (basesUbo != 0) env.ubos[basesUbo - 1] = BufferView{reinterpret_cast<uint8_t*>(env.threadgroupBases), sizeof env.threadgroupBases};
    const ProgramHeader& h = code->header();
    const uint32_t threads = local[0] * local[1] * local[2];
    // (counts read from a buffer may be anything: their product past 64 bits, or more than a GPU's watchdog would let it do.
    // As with a draw's, what would take minutes is a mistake of whoever wrote them)
    constexpr uint64_t kMostThreads = uint64_t(1) << 32;
    uint64_t left = kMostThreads / threads;
    for (uint32_t g : groups) left /= g;
    if (left == 0) return;
    const uint64_t total = uint64_t(groups[0]) * groups[1] * groups[2];
    const bool takesTurns = (h.flags & kHasBarrier) != 0;
    // small groups that keep nothing of their own share a batch: a kernel dispatched a thread a group still runs 32 at a time
    const bool packed = threads < kLanes && !takesTurns && sharedBytes == 0 && !code->crosses;
    const uint32_t perGroup = packed ? 1 : (threads + kLanes - 1) / kLanes;
    const uint32_t together = takesTurns ? perGroup : 1;
    const uint64_t lanes = total * threads;
    const uint64_t work = packed ? (lanes + kLanes - 1) / kLanes : total;
    const uint32_t share = uint32_t(std::max<uint64_t>(std::max<uint64_t>(1, 16 / perGroup), (work + 0xffffff) / 0x1000000));
    const uint64_t shares = (work + share - 1) / share;
    static std::atomic<uint64_t> serials{0};
    const uint64_t serial = ++serials;

    parallel(uint32_t(shares), [&](uint32_t part, uint32_t) {
        static thread_local uint64_t prepared = 0;
        ComputeRoom& room = computeRoom();
        uint32_t* slots = room.slots.take(size_t(h.slots) * kLanes * together);
        uint32_t* systems = room.systems.take(size_t(kSystemCount) * kLanes * together);
        uint8_t* scratch = room.scratch.take(size_t(h.scratchBytes) * kLanes * together + 64);
        uint8_t* shared = room.shared.take(sharedBytes + 64);
        Batch* batches = room.batches.take(together);
        if (prepared != serial) {
            for (uint32_t b = 0; b < together; b++) {
                Batch& x = *new (&batches[b]) Batch;
                x.words = code->words.data();
                x.slots = slots + size_t(b) * h.slots * kLanes;
                x.env = &env;
                x.shared = shared, x.sharedBytes = sharedBytes;
                x.scratch = scratch + size_t(b) * h.scratchBytes * kLanes;
                uint32_t (*s)[kLanes] = reinterpret_cast<uint32_t (*)[kLanes]>(systems + size_t(b) * kSystemCount * kLanes);
                memset(s, 0, sizeof(uint32_t) * kSystemCount * kLanes);
                for (uint32_t a = 0; a < 3; a++) {
                    LANES s[kSysGroupsX + a][i] = groups[a];
                    LANES s[kSysSizeX + a][i] = local[a];
                }
                LANES s[kSysNumSubgroups][i] = (threads + kLanes - 1) / kLanes;
                LANES s[kSysLane][i] = i;
                LANES s[kSysLanes][i] = kLanes;
                x.system = s;
                runPreamble(x);
            }
            prepared = serial;
        }
        // the lanes of batch B: COUNT threads from thread FIRST of group GROUP on
        auto fill = [&](Batch& x, uint64_t group, uint32_t first, uint32_t count) {
            uint32_t (*s)[kLanes] = const_cast<uint32_t (*)[kLanes]>(x.system);
            uint32_t g[3] = {uint32_t(group % groups[0]), uint32_t(group / groups[0] % groups[1]), uint32_t(group / groups[0] / groups[1])};
            uint32_t t[3] = {first % local[0], first / local[0] % local[1], first / local[0] / local[1]};
            uint32_t index = first;
            for (uint32_t i = 0; i < count; i++) {
                for (uint32_t a = 0; a < 3; a++) s[kSysLocalX + a][i] = t[a], s[kSysGroupX + a][i] = g[a];
                s[kSysLocalIndex][i] = index;
                s[kSysSubgroupId][i] = first / kLanes;
                if (++t[0] == local[0]) t[0] = 0, t[1]++;
                if (t[1] == local[1]) t[1] = 0, t[2]++;
                if (++index == threads) {
                    index = t[0] = t[1] = t[2] = 0;
                    if (++g[0] == groups[0]) g[0] = 0, g[1]++;
                    if (g[1] == groups[1]) g[1] = 0, g[2]++;
                }
            }
            x.active = x.covered = count == kLanes ? ~0u : (1u << count) - 1;
            start(x);
        };
        const uint64_t from = uint64_t(part) * share, to = std::min(work, from + share);
        for (uint64_t w = from; w < to; w++) {
            if (packed) {
                const uint64_t first = w * kLanes;
                fill(batches[0], first / threads, uint32_t(first % threads), uint32_t(std::min<uint64_t>(kLanes, lanes - first)));
                engine::cpu::run(batches[0]);
                continue;
            }
            if (sharedBytes != 0) memset(shared, 0, sharedBytes);
            if (!takesTurns) {
                for (uint32_t b = 0; b < perGroup; b++) {
                    fill(batches[0], w, b * kLanes, std::min(kLanes, threads - b * kLanes));
                    engine::cpu::run(batches[0]);
                }
                continue;
            }
            uint32_t waiting = 0;   // (at most 32 batches: 1024 threads)
            for (uint32_t b = 0; b < perGroup; b++) {
                fill(batches[b], w, b * kLanes, std::min(kLanes, threads - b * kLanes));
                waiting |= 1u << b;
            }
            while (waiting != 0) {
                for (uint32_t m = waiting; m != 0; m &= m - 1) {
                    const uint32_t b = uint32_t(__builtin_ctz(m));
                    if (!engine::cpu::run(batches[b])) waiting &= ~(1u << b);
                }
            }
        }
    });
}

// --- a draw ------------------------------------------------------------------------------------------------------------------------------

using blend::How;
using setup::Tri;

// what one worker made of a run of a draw's primitives: the triangles, and the varyings of the vertices clipping made, in as
// many parts as it took
struct Piece {
    struct Part {
        std::unique_ptr<Tri[]> tris;
        std::unique_ptr<float[]> made;
        uint32_t count = 0;
    };
    std::vector<Part> parts;
};

// memory that is written before it is read, so nobody need clear it
template <typename T>
using Words = std::unique_ptr<T[]>;
template <typename T>
void make(Words<T>& w, uint64_t count) {
    w.reset(new T[size_t(count)]);
}

struct DrawJob {
    std::shared_ptr<const Code> vs, fs;
    const char* name = nullptr;    // the program's, kept with its code (State::names)
    Environment vsEnv, fsEnv;
    std::vector<attributes::Attribute> fetches;
    Draw d;
    BufferView indices, arguments;
    uint8_t* counter = nullptr;    // the visibility result's 64-bit word
    How blend[kMaxColorOutputs] = {};
    uint32_t written = 0;          // colour attachments the fragment stage writes
    uint32_t stride = 0;           // the words of a vertex's varyings kept: as far as the fragment stage reads
    uint8_t clips = 0;             // the clip distances the vertex stage writes
    bool pointSize = false, dual = false, writesDepth = false, writesMask = false, early = false, fetchesTarget = false, perSample = false;
    bool rasterizes = true;       // false: the vertices are shaded, for what they store, and that is all
    bool toCoverage = false;      // the alpha of colour 0 says how many of a pixel's samples are drawn
    uint32_t toOne = 0;           // the colours written with an alpha of 1, a bit each
    uint32_t sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;   // the scissor and the viewport, inside the window
    uint64_t serial = 0;
    // what lies under it in the pass's colours is not seen again (a bit a colour), and it leaves nothing but colours
    uint32_t hides = 0;
    bool onlyColours = false;

    // made by run(), let go of when the pass's tiles are done
    Words<float> position, distances, sizes, varyings;
    Words<uint32_t> primitives;    // the vertices of each, SIDES a primitive
    std::vector<Piece> pieces;
    tile::Draw look{};             // what the tiles are told of it

    bool geometry();               // false: nothing of it can be seen
    void shade(uint32_t instances, const uint32_t* vertices, uint32_t firstVertex, uint32_t vertexCount, uint32_t baseVertex, uint32_t baseInstance);
};

struct VertexRoom {
    Room<uint32_t> slots, systems, attributes, outputs;
    Room<uint8_t> scratch;
    uint64_t serial = 0;
};
VertexRoom& vertexRoom() {
    static thread_local VertexRoom r;
    return r;
}

// VERTICES: which each is, or nullptr where they follow FIRST_VERTEX
void DrawJob::shade(uint32_t instances, const uint32_t* vertices, uint32_t firstVertex, uint32_t vertexCount, uint32_t baseVertex,
                    uint32_t baseInstance) {
    const ProgramHeader& h = vs->header();
    const uint64_t total = uint64_t(instances) * vertexCount;
    make(position, 4 * total);
    if (pointSize) make(sizes, total);
    if (clips != 0) make(distances, 8 * total);
    make(varyings, stride * total);
    const uint64_t batches = (total + kLanes - 1) / kLanes;
    const uint32_t share = 4;
    parallel(uint32_t((batches + share - 1) / share), [&](uint32_t part, uint32_t) {
        VertexRoom& room = vertexRoom();
        uint32_t* slots = room.slots.take(size_t(h.slots) * kLanes);
        auto* systems = reinterpret_cast<uint32_t (*)[kLanes]>(room.systems.take(size_t(kSystemCount) * kLanes));
        auto* given = reinterpret_cast<uint32_t (*)[kLanes]>(room.attributes.take(size_t(kAttributeLanes) * kLanes));
        auto* outputs = reinterpret_cast<uint32_t (*)[kLanes]>(room.outputs.take(size_t(kMaxOutputs) * kLanes));
        Batch x;
        x.words = vs->words.data();
        x.slots = slots;
        x.env = &vsEnv;
        x.scratch = room.scratch.take(size_t(h.scratchBytes) * kLanes + 64);
        x.system = systems;
        x.attributes = given;
        x.outputs = outputs;
        if (room.serial != serial) {
            memset(systems, 0, sizeof(uint32_t) * kSystemCount * kLanes);
            memset(outputs, 0, sizeof(uint32_t) * kMaxOutputs * kLanes);
            LANES systems[kSysBaseVertex][i] = baseVertex;
            LANES systems[kSysFirstVertex][i] = baseVertex;
            LANES systems[kSysBaseInstance][i] = baseInstance;
            LANES systems[kSysLane][i] = i;
            LANES systems[kSysLanes][i] = kLanes;
            runPreamble(x);
            room.serial = serial;
        }
        for (uint64_t b = uint64_t(part) * share; b < std::min(batches, uint64_t(part + 1) * share); b++) {
            const uint64_t first = b * kLanes;
            const uint32_t count = uint32_t(std::min<uint64_t>(kLanes, total - first));
            uint32_t vertex[kLanes] = {}, instance[kLanes] = {};
            for (uint32_t i = 0; i < count; i++) {
                const uint64_t at = first + i;
                const uint32_t v = uint32_t(at % vertexCount);
                vertex[i] = vertices == nullptr ? firstVertex + v : vertices[v] + baseVertex;
                instance[i] = uint32_t(at / vertexCount);
            }
            memcpy(systems[kSysVertexId], vertex, sizeof vertex);
            memcpy(systems[kSysInstanceId], instance, sizeof instance);
            for (const attributes::Attribute& f : fetches) {
                if (!f.perInstance) {
                    attributes::fetch(f, vertex, count, given + 4 * f.location);
                    continue;
                }
                uint32_t step[kLanes] = {};
                for (uint32_t i = 0; i < count; i++) step[i] = baseInstance + instance[i] / f.rate;
                attributes::fetch(f, step, count, given + 4 * f.location);
            }
            x.active = x.covered = count == kLanes ? ~0u : (1u << count) - 1;
            start(x);
            while (run(x)) {}
            auto kept = [&](uint32_t output, uint32_t channels, Words<float>& to) {
                assemble::keep(outputs + output, channels, count, reinterpret_cast<uint32_t*>(to.get()) + first * channels);
            };
            kept(kOutPosition, 4, position);
            if (pointSize) kept(kOutPointSize, 1, sizes);
            if (clips != 0) kept(kOutClip, 8, distances);
            kept(kOutVaryings, stride, varyings);
        }
    });
}

bool DrawJob::geometry() {
    pieces.clear();
    primitives.reset();
    uint32_t count = d.vertexCount, instances = d.instanceCount, first = d.vertexStart, baseInstance = d.baseInstance;
    uint32_t baseVertex = uint32_t(d.baseVertex);
    uint64_t indexFrom = 0;
    const bool indexed = indices.data != nullptr;
    if (arguments.data != nullptr) {
        uint32_t a[5] = {};
        memcpy(a, arguments.data, indexed ? 20 : 16);
        count = a[0], instances = a[1];
        if (indexed) indexFrom = a[2], baseVertex = a[3], baseInstance = a[4];
        else first = a[2], baseInstance = a[3];
        // (what a GPU would spend minutes on is a mistake of whoever wrote the words)
        if (uint64_t(count) * instances > (1u << 26)) return false;
    }
    if (count == 0 || instances == 0) return false;

    Words<uint32_t> index, vertices;   // the vertices as drawn; those to shade, each once
    uint32_t vertexCount = count, restart = ~0u;
    if (indexed) {
        const assemble::Indices in{indices.data, indices.bytes, indexFrom, d.indexType != 0, count};
        uint32_t range[2];
        make(index, count);
        if (!assemble::read(in, index.get(), range)) return false;
        restart = in.restart();
        Words<uint32_t> places;
        const size_t room = assemble::placesFor(count, range);
        make(places, room), make(vertices, count);
        vertexCount = assemble::once(index.get(), count, restart, range, places.get(), room, vertices.get());
    }
    if (uint64_t(vertexCount) * instances > (1u << 28)) return false;

    if (!rasterizes) {
        shade(instances, vertices.get(), first, vertexCount, indexed ? baseVertex : first, baseInstance);
        return false;
    }

    if (!indexed) {
        make(index, count);
        std::iota(index.get(), index.get() + count, 0u);
    }
    // (an index is a place among the vertices now, and no draw has enough of them for a place to be the restart's value)
    const uint32_t sides = assemble::sidesOf(d.primitive);
    make(primitives, assemble::mostWords(d.primitive, count));
    const uint32_t each = uint32_t(assemble::primitives(d.primitive, index.get(), count, restart, primitives.get()) / sides);
    // (as many as can be counted, and set up in a time anybody waits for: an index buffer may name few vertices many times over)
    if (each == 0 || uint64_t(each) * instances > (1u << 28)) return false;

    shade(instances, vertices.get(), first, vertexCount, indexed ? baseVertex : first, baseInstance);

    setup::Draw in{};
    in.position = position.get(), in.varyings = varyings.get();
    in.distances = distances.get(), in.sizes = sizes.get();
    in.vertices = uint64_t(vertexCount) * instances;
    in.primitives = primitives.get(), in.sides = sides, in.each = each, in.perInstance = vertexCount, in.stride = stride, in.clips = clips;
    in.is = (d.depthClamp ? setup::Draw::kDepthClamp : 0u) | (d.outlined ? setup::Draw::kOutlined : 0u) | (d.winding != 0 ? setup::Draw::kCounterClockwise : 0u);
    in.cull = d.cullMode;
    const Viewport& v = d.viewport;
    in.centre[0] = float(v.x + v.width * 0.5), in.centre[1] = float(v.y + v.height * 0.5);
    in.half[0] = float(v.width * 0.5), in.half[1] = float(v.height * 0.5);
    in.near = float(v.znear), in.range = float(v.zfar - v.znear);
    in.guard[0] = float(setup::kGuard / (v.width * 0.5)), in.guard[1] = float(setup::kGuard / (v.height * 0.5));
    in.seen[0] = int32_t(sx0), in.seen[1] = int32_t(sy0), in.seen[2] = int32_t(sx1), in.seen[3] = int32_t(sy1);
    in.bias[0] = d.bias.constant, in.bias[1] = d.bias.slope, in.bias[2] = d.bias.clamp;
    const uint64_t total = uint64_t(each) * instances;
    constexpr uint32_t kShare = 1024;
    pieces.resize(size_t((total + kShare - 1) / kShare));
    parallel(uint32_t(pieces.size()), [&](uint32_t i, uint32_t) {
        uint32_t at = uint32_t(i * uint64_t(kShare));
        const uint32_t end = uint32_t(std::min<uint64_t>(total, (i + 1ull) * kShare));
        while (at < end) {
            // (few draws clip anything: the first part has no room for it, and one that ended early may have ended for that)
            Piece::Part part;
            setup::Room room{};
            room.trisRoom = end - at + setup::kMostTris;
            part.tris.reset(new Tri[room.trisRoom]);
            if (!pieces[i].parts.empty()) {
                room.madeRoom = std::min(end - at, 16u) * setup::kMostCorners * stride;
                part.made.reset(new float[room.madeRoom]);
            }
            room.tris = part.tris.get(), room.made = part.made.get();
            at = setup::run(in, at, end, &room);
            part.count = room.trisCount;
            pieces[i].parts.push_back(std::move(part));
        }
    });
    return true;
}

// --- a pass's tiles -------------------------------------------------------------------------------------------------------------------------

struct PassJob : tile::Pass {
    uint32_t clears = 0;            // the attachments cleared as it begins; 8 the depth's bit, 9 the stencil's
    double clearColors[kMaxColorOutputs][4] = {};
    float clearDepth = 1;
    uint8_t clearStencil = 0;
    std::vector<std::unique_ptr<DrawJob>> draws;
    std::vector<Blit> resolves;
    bool stores = false;            // a stage of one of its draws writes memory other than its outputs

    void run();
};

// what the tiles need to know of D in this pass
tile::Draw lookOf(const PassJob& p, const DrawJob& j) {
    using tile::Draw;
    const Draw::Bits none = 0;
    const auto bit = [&](bool on, Draw::Bits b) { return on ? b : none; };
    Draw d{};
    d.words = j.fs->words.data(), d.env = &j.fsEnv;
    d.varyings = j.fs->varyings.data(), d.varyingCount = j.fs->varyings.size(), d.systems = j.fs->systems;
    d.counter = reinterpret_cast<uint64_t*>(j.counter), d.name = j.name;
    for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
        d.blend[k] = j.blend[k];
        if ((j.written >> k & 1) && p.color[k].data != nullptr && j.blend[k].channels != 0) d.lands |= 1u << k;
    }
    const auto& [depth, stencil] = std::tie(j.d.depth, j.d.stencil);
    if (p.depth.data != nullptr && (depth.compare != 7 || depth.write)) d.tests.is |= depth::Tests::kDepth;
    if (p.stencil.data != nullptr && stencil.enabled) d.tests.is |= depth::Tests::kStencil;
    d.tests.compare = depth.compare;
    auto face = [](const StencilFace& f, uint32_t reference) {
        return depth::Face{f.compare, {f.stencilFail, f.depthFail, f.pass}, f.readMask, f.writeMask, reference};
    };
    d.tests.faces[0] = face(stencil.front, stencil.frontReference), d.tests.faces[1] = face(stencil.back, stencil.backReference);
    d.low = float(std::min(j.d.viewport.znear, j.d.viewport.zfar)), d.high = float(std::max(j.d.viewport.znear, j.d.viewport.zfar));
    d.toOne = j.toOne, d.hides = j.hides;
    d.is = bit(j.dual, Draw::kDual) | bit(j.writesDepth, Draw::kWritesDepth) | bit(j.writesMask, Draw::kWritesMask) | bit(j.early, Draw::kEarly) | bit(j.fetchesTarget, Draw::kFetches) |
           bit(j.perSample, Draw::kPerSample) | bit(j.toCoverage, Draw::kToCoverage) | bit(j.onlyColours, Draw::kOnlyColours) | bit(j.fs->moves, Draw::kMoves) | bit(depth.write, Draw::kKeepsDepth);
    // a triangle of one colour may be laid down as one where nothing is asked of a pixel but that it is covered
    bool washes = p.shortWays && j.fs->steady && p.samples == 1 && d.counter == nullptr && d.toOne == 0 && d.tests.is == 0 &&
                  (d.is & (Draw::kDual | Draw::kWritesDepth | Draw::kWritesMask | Draw::kToCoverage)) == 0;
    for (uint32_t k = 0; k < kMaxColorOutputs && washes; k++) washes = (d.lands >> k & 1) == 0 || target::washes(p.color[k], d.blend[k]);
    d.is |= bit(washes, Draw::kWashes);
    return d;
}

void PassJob::run() {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if ((clears >> i & 1) && color[i].data != nullptr) clearColor(color[i], samples, clearColors[i]);
    }
    if ((clears >> 8 & 1) && depth.data != nullptr) {
        fillRect(depth.data, depth.pitch, depth.width * samples, depth.height, reinterpret_cast<const uint8_t*>(&clearDepth), 4);
    }
    if ((clears >> 9 & 1) && stencil.data != nullptr) fillRect(stencil.data, stencil.pitch, stencil.width * samples, stencil.height, &clearStencil, 1);

    const uint32_t across = (width + kTile - 1) / kTile, down = (height + kTile - 1) / kTile;
    std::vector<std::vector<tile::Item>> bins(size_t(across) * down);
    size_t slots = 0, scratch = 0;  // the most any stage in them needs
    shortWays = cpu::shortWays(), watched = load::byProgram.load(std::memory_order_relaxed);
    size_t waiting = 0, first = 0;
    static std::atomic<uint64_t> serials{0};
    auto tiles = [&](size_t end) {
        std::vector<uint32_t> used;
        for (uint32_t i = 0; i < bins.size(); i++) {
            if (!bins[i].empty()) used.push_back(i);
        }
        // (the fullest first: the last to finish is then a small one)
        std::sort(used.begin(), used.end(), [&](uint32_t a, uint32_t b) { return bins[a].size() != bins[b].size() ? bins[a].size() > bins[b].size() : a < b; });
        parallel(uint32_t(used.size()), [&](uint32_t i, uint32_t) {
            static thread_local Room<uint32_t> words;
            static thread_local Room<uint8_t> bytes;
            const auto& bin = bins[used[i]];
            tile::paint(*this, used[i] % across, used[i] / across, bin.data(), bin.size(), tile::Room{words.take(slots), bytes.take(scratch)});
        });
        for (auto& b : bins) b.clear();
        for (size_t i = first; i < end; i++) {
            DrawJob& d = *draws[i];
            d.pieces = std::vector<Piece>(), d.position = {}, d.distances = {}, d.sizes = {}, d.varyings = {}, d.primitives = {};
        }
        first = end;
        waiting = 0;
    };
    for (size_t i = 0; i < draws.size(); i++) {
        DrawJob& d = *draws[i];
        d.serial = ++serials;
        if (d.counter != nullptr && d.d.visibilityReset) memset(d.counter, 0, 8);
        if (!d.geometry()) continue;
        d.look = lookOf(*this, d);
        const ProgramHeader& h = d.fs->header();
        slots = std::max(slots, size_t(h.slots) * kLanes), scratch = std::max(scratch, size_t(h.scratchBytes) * kLanes + 64);
        for (const Piece& piece : d.pieces) {
            for (const Piece::Part& part : piece.parts) {
                for (const Tri* t = part.tris.get(); t != part.tris.get() + part.count; t++) {
                    for (uint32_t ty = uint32_t(t->y0) / kTile; ty <= uint32_t(t->y1 - 1) / kTile; ty++) {
                        for (uint32_t tx = uint32_t(t->x0) / kTile; tx <= uint32_t(t->x1 - 1) / kTile; tx++) bins[size_t(ty) * across + tx].push_back({&d.look, t});
                    }
                }
                waiting += part.count;
            }
        }
        if (waiting > (1u << 18)) tiles(i + 1);   // (a pass of many triangles in parts: their memory goes back in between)
    }
    tiles(draws.size());
    for (const Blit& b : resolves) runBlit(b);
}

}  // namespace

namespace {
std::atomic<int> gShort{-1};
}
void setShortWays(bool on) { gShort = on; }
bool shortWays() {
    int v = gShort;
    if (v < 0) {
        const char* e = getenv("ARCTURUS_ENGINE_SHORT");
        gShort = v = e == nullptr || strcmp(e, "0") != 0;
    }
    return v != 0;
}

// --- recording ---------------------------------------------------------------------------------------------------------------------------------

struct Recorder::State {
    // a name for as long as the process lives: there are as many as there are programs
    static const char* keep(const std::string& name) {
        if (!load::byProgram.load(std::memory_order_relaxed)) return nullptr;
        static std::mutex lock;
        static std::set<std::string>* all = new std::set<std::string>;
        std::lock_guard<std::mutex> g(lock);
        return all->insert(name).first->c_str();
    }
    std::vector<std::function<void()>> jobs;
    std::shared_ptr<PassJob> open;
    // what the open pass draws into, to tell whether the next draw is another of it. (Its size and its rows too: two textures over
    // one buffer, or one surface, may differ in those alone, and the open pass has tiles for its own window only)
    struct Place {
        const uint8_t* data;
        uint32_t format, width, height;
        uint64_t pitch;
        const Texture* resolve;
        uint32_t resolveLevel;
        bool operator==(const Place& o) const {
            return data == o.data && format == o.format && width == o.width && height == o.height && pitch == o.pitch && resolve == o.resolve &&
                   resolveLevel == o.resolveLevel;
        }
        static Place of(const Target& t, uint32_t format, const Texture* resolve = nullptr, uint32_t resolveLevel = 0) {
            return Place{t.data, format, t.width, t.height, t.pitch, resolve, resolveLevel};
        }
    } places[kMaxColorOutputs + 2] = {};
    std::unordered_multimap<const uint32_t*, std::shared_ptr<const Code>> codes;   // by where a program's words were: compared before one is believed

    std::shared_ptr<const Code> codeOf(const Kernel& k, uint32_t as, std::string* why) {
        std::shared_ptr<const Code> c = read(k, why);
        if (c != nullptr && (c->as & as) == 0) {
            refuse(why, std::string(nameOf(k)) + " is a program that cannot run as " + (as == kRunsAsKernel ? "a kernel" : as == kRunsAsVertex ? "a vertex stage" : "a fragment stage"));
            return nullptr;
        }
        return c;
    }
    std::shared_ptr<const Code> read(const Kernel& k, std::string* why) {
        if (!isProgram(k)) {
            refuse(why, std::string(nameOf(k)) + " was compiled for a GPU: this device is the processor");
            return nullptr;
        }
        const auto [from, to] = codes.equal_range(k.words);
        for (auto it = from; it != to; ++it) {
            if (it->second->words.size() == k.numWords && memcmp(it->second->words.data(), k.words, 4 * size_t(k.numWords)) == 0) return it->second;
        }
        std::string bad;
        if (!verify(k.words, k.numWords, &bad)) {
            refuse(why, std::string(nameOf(k)) + ": " + bad);
            return nullptr;
        }
        return codes.emplace(k.words, readCode(k))->second;
    }
    bool begin(const RenderPass& pass, std::shared_ptr<PassJob>* out, Place* at, std::string* why);
};

Recorder::Recorder() : s_(std::make_unique<State>()) {}
Recorder::~Recorder() = default;

namespace {

bool blitOf(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear, uint32_t rotation,
            Blit* out, std::string* why) {
    if (!check::blit(src, srcLevel, s, dst, dstLevel, d, linear, rotation, why)) return false;
    const FormatInfo& sf = src.info();
    const bool filtered = src.samples() != 1 || (linear && (s.w != d.w || s.h != d.h));
    if (filtered && !formatServed(src.format())) return refuse(why, std::string("a filtered copy of ") + sf.name + ": the processor has no decoder for it");
    *out = Blit{};
    const Target from = targetOf(src, srcLevel, s.slice), to = targetOf(dst, dstLevel, d.slice);
    const bool resolves = src.samples() > 1, scales = !resolves && rotation == 0 && (s.w != d.w || s.h != d.h);
    out->way = resolves ? (sf.element == kElemFloat && !sf.depth ? blit::Way::kMean : blit::Way::kFirst)
               : scales ? (linear ? blit::Way::kLinear : blit::Way::kNearest)
               : rotation != 0 ? blit::Way::kTurn : blit::Way::kCopy;
    const uint32_t bw = out->way == blit::Way::kCopy ? sf.blockW : 1, bh = out->way == blit::Way::kCopy ? sf.blockH : 1;
    out->bpp = to.bpp, out->samples = src.samples(), out->turn = rotation;
    out->format = src.format(), out->plain = blit::plainOf(src.format());
    out->fromPitch = from.pitch, out->toPitch = to.pitch;
    out->from = from.data + uint64_t(s.y / bh) * from.pitch + uint64_t(s.x / bw) * out->samples * out->bpp;
    out->to = to.data + uint64_t(d.y / bh) * to.pitch + uint64_t(d.x / bw) * out->bpp;
    out->fromWidth = (s.w + bw - 1) / bw, out->fromHeight = (s.h + bh - 1) / bh;
    out->width = (d.w + bw - 1) / bw, out->height = (d.h + bh - 1) / bh;
    return true;
}

}  // namespace

bool Recorder::State::begin(const RenderPass& pass, std::shared_ptr<PassJob>* out, Place* at, std::string* why) {
    if (!render::checkTarget(pass, why)) return false;
    auto p = std::make_shared<PassJob>();
    const auto [w, h] = render::windowOf(pass);
    p->width = w, p->height = h;
    auto served = [&](const Texture& t) {
        if (t.contents() == nullptr) return refuse(why, "an attachment whose memory is mapped nowhere in this process");
        return formatServed(t.format()) || refuse(why, std::string("a ") + t.info().name + " attachment: the processor has no code to write it");
    };
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        at[i] = Place{};
        if (a.texture == nullptr) continue;
        if (!served(*a.texture)) return false;
        p->samples = a.texture->samples();
        p->color[i] = targetOf(*a.texture, a.level, a.slice);
        at[i] = Place::of(p->color[i], uint32_t(a.texture->format()), a.resolve, a.resolveLevel);
        if (a.load == LoadAction::kClear) {
            for (uint32_t c = 0; c < 4; c++) {
                if (!std::isfinite(a.clearColor[c])) return refuse(why, "a clear colour with a non-finite channel");
            }
            p->clears |= 1u << i;
            memcpy(p->clearColors[i], a.clearColor, sizeof p->clearColors[i]);
        }
        if (a.resolve != nullptr) {
            Blit b;
            const render::BlitRect from{0, 0, p->color[i].width, p->color[i].height, a.slice}, to{0, 0, from.w, from.h};
            if (!blitOf(*a.texture, a.level, from, *a.resolve, a.resolveLevel, to, false, 0, &b, why)) return false;
            p->resolves.push_back(b);
        }
    }
    at[8] = at[9] = Place{};
    if (pass.depth != nullptr) {
        if (!served(*pass.depth)) return false;
        p->samples = pass.depth->samples();
        p->depth = targetOf(*pass.depth, pass.depthLevel, pass.depthSlice);
        at[8] = Place::of(p->depth, uint32_t(pass.depth->format()));
        if (pass.depthLoad == LoadAction::kClear) p->clears |= 1u << 8;
        p->clearDepth = float(pass.clearDepth);
    }
    if (pass.stencil != nullptr) {
        const Texture& t = *pass.stencil;
        p->stencil = p->depth;
        p->stencil.data = static_cast<uint8_t*>(t.contents()) + t.stencilOffset();
        p->stencil.pitch = t.stencilPitch();
        p->stencil.bpp = 1;
        at[9] = Place::of(p->stencil, 0);
        if (pass.stencilLoad == LoadAction::kClear) p->clears |= 1u << 9;
        p->clearStencil = uint8_t(pass.clearStencil);
    }
    if (p->samples != 1 && p->samples != 2 && p->samples != 4) return refuse(why, "a pass of " + n(p->samples) + " samples a pixel: 1, 2 and 4 are served");
    *out = std::move(p);
    return true;
}

void Recorder::endPass() { s_->open.reset(); }
// (a pass shades the vertices of its draws first and its pixels after, so a later draw would not see what a pixel stored)
void Recorder::barrier() {
    if (s_->open != nullptr && s_->open->stores) endPass();
}
bool Recorder::empty() const { return s_->jobs.empty(); }

bool Recorder::clear(const RenderPass& pass, std::string* why) {
    std::shared_ptr<PassJob> p;
    State::Place at[kMaxColorOutputs + 2];
    if (!s_->begin(pass, &p, at, why)) return false;
    endPass();
    s_->jobs.push_back([p] { p->run(); });
    return true;
}

bool Recorder::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                    uint32_t rotation, std::string* why) {
    Blit b;
    if (!blitOf(src, srcLevel, s, dst, dstLevel, d, linear, rotation, &b, why)) return false;
    endPass();
    s_->jobs.push_back([b] { runBlit(b); });
    return true;
}

void Recorder::copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) {
    endPass();
    const uint8_t* a = static_cast<const uint8_t*>(from.contents()) + fromOffset;
    uint8_t* b = static_cast<uint8_t*>(to.contents()) + toOffset;
    s_->jobs.push_back([a, b, length] { memmove(b, a, length); });
}
bool Recorder::copyRows(const render::RowsCopy& c, const Texture& t, bool intoTexture, std::vector<render::Rows> rows, std::string*) {
    const Buffer &from = intoTexture ? *c.buffer : *t.buffer(), &to = intoTexture ? *t.buffer() : *c.buffer;
    endPass();
    const uint8_t* a = static_cast<const uint8_t*>(from.contents());
    uint8_t* b = static_cast<uint8_t*>(to.contents());
    for (render::Rows& r : rows) r.from -= from.gpuAddress(), r.to -= to.gpuAddress();
    s_->jobs.push_back([a, b, rows = std::move(rows)] {
        for (const render::Rows& r : rows) {
            const uint64_t row = r.width * r.bytes;
            runRows(r.height, row, [&](uint32_t y, uint32_t last) {
                for (; y < last; y++) memmove(b + r.to + y * r.toPitch, a + r.from + y * r.fromPitch, row);
            });
        }
    });
    return true;
}
void Recorder::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    endPass();
    uint8_t* at = static_cast<uint8_t*>(b.contents()) + offset;
    s_->jobs.push_back([at, length, value] { memset(at, value, length); });
}

bool Recorder::dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& b, std::string* why) {
    uint32_t shared = 0;
    if (!check::dispatch(k, args == nullptr ? groups : nullptr, local, b, &shared, why)) return false;
    auto d = std::make_shared<Dispatch>();
    if ((d->code = s_->codeOf(k, kRunsAsKernel, why)) == nullptr) return false;
    if (!bindBuffers(k, b, &d->env, why) || !bindTextures(k, b, false, &d->env, why)) return false;
    if (b.threadgroupBasesUbo != 0 && b.threadgroupBasesUbo <= 32) {
        d->basesUbo = b.threadgroupBasesUbo;
        if (!b.threadgroupBases.empty()) memcpy(d->env.threadgroupBases, b.threadgroupBases.data(), 4 * b.threadgroupBases.size());
    }
    for (uint32_t i = 0; i < 3; i++) d->groups[i] = args == nullptr ? groups[i] : 0, d->local[i] = local[i];
    d->sharedBytes = shared;
    if (args != nullptr) d->indirect = static_cast<const uint8_t*>(args->contents()) + argsOffset;
    endPass();
    s_->jobs.push_back([d] { d->run(); });
    return true;
}

bool Recorder::draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsb, const Bindings& fsb, bool* opened, std::string* why) {
    *opened = false;
    const Stage &vs = program.vs, &fs = program.fs;
    auto j = std::make_unique<DrawJob>();
    if ((j->vs = s_->codeOf(vs.k, kRunsAsVertex, why)) == nullptr || (j->fs = s_->codeOf(fs.k, kRunsAsFragment, why)) == nullptr) return false;
    j->name = s_->keep(std::string(nameOf(vs.k)) + "+" + nameOf(fs.k));
    if (vs.writesLayer || vs.writesViewport) return refuse(why, std::string(nameOf(vs.k)) + " picks a layer or a viewport: one of each is served");
    check::Window window;
    if (!check::draw(program, pass, d, vsb, &window, why)) return false;
    if (d.indirect != nullptr) j->arguments = BufferView{static_cast<uint8_t*>(d.indirect->contents()) + d.indirectOffset, d.indexBuffer != nullptr ? 20u : 16u};
    if (d.indexBuffer != nullptr) j->indices = BufferView{static_cast<uint8_t*>(d.indexBuffer->contents()) + d.indexOffset, d.indexBuffer->length() - d.indexOffset};
    if (d.visibilityMode != 0) j->counter = static_cast<uint8_t*>(d.visibility->contents()) + d.visibilityOffset;
    // --- the pass: the open one when it draws into the same memory and nothing is to be cleared ---
    std::shared_ptr<PassJob> p;
    State::Place at[kMaxColorOutputs + 2];
    if (!s_->begin(pass, &p, at, why)) return false;
    const bool joins = s_->open != nullptr && p->clears == 0 && std::equal(at, at + kMaxColorOutputs + 2, s_->places);
    j->sx0 = window.drawn.x, j->sy0 = window.drawn.y, j->sx1 = window.drawn.x + window.drawn.width, j->sy1 = window.drawn.y + window.drawn.height;
    // --- what the stages read ---
    for (uint32_t i = 0; i < vs.numInputs; i++) {
        constexpr uint32_t kGeneric0 = 15;   // VERT_ATTRIB_GENERIC0
        if (vs.inputs[i].sysval || vs.inputs[i].slot < kGeneric0) continue;
        attributes::Attribute f{};
        f.location = vs.inputs[i].slot - kGeneric0;
        const VertexAttribute& a = program.vertexDescriptor.attributes[f.location];
        const VertexLayout& l = program.vertexDescriptor.layouts[a.bufferIndex];
        if (!attributes::describe(a.format, &f)) return refuse(why, "[[attribute(" + n(f.location) + ")]] is MTLVertexFormat " + n(uint32_t(a.format)) + ", which the processor does not read");
        const Binding& x = vsb.buffers[a.bufferIndex];
        f.from = BufferView{static_cast<uint8_t*>(x.buffer->contents()) + x.offset, x.buffer->length() - x.offset};
        f.stride = l.step == VertexStep::kConstant ? 0 : l.stride, f.offset = a.offset, f.rate = std::max(1u, l.stepRate);
        f.perInstance = l.step == VertexStep::kPerInstance;
        j->fetches.push_back(f);
    }
    if (!bindBuffers(vs.k, vsb, &j->vsEnv, why) || !bindBuffers(fs.k, fsb, &j->fsEnv, why)) return false;
    if (!bindTextures(vs.k, vsb, true, &j->vsEnv, why) || !bindTextures(fs.k, fsb, true, &j->fsEnv, why)) return false;
    // --- what is written ---
    const ProgramHeader& fh = j->fs->header();
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (fs.colorRegid[i] == a6xx::kRegidNone || p->color[i].data == nullptr) continue;
        const ColorBlend& b = i == 0 ? program.blend : program.moreBlend[i - 1];
        const ColorRange range = p->color[i].range;
        How& o = j->blend[i];
        o = How{};
        for (uint32_t c = 0; c < 4; c++) o.channels |= (b.writeMask & (8u >> c)) != 0 ? 1u << c : 0;
        o.is = (b.enabled ? How::kOn : 0) | (shortWays() ? 0 : How::kLong);
        o.range = range == ColorRange::kUnorm ? How::kUnorm : range == ColorRange::kSnorm ? How::kSnorm : 0;
        o.rgbOp = b.rgbOp, o.alphaOp = b.alphaOp, o.srcRgb = b.srcRgb, o.dstRgb = b.dstRgb, o.srcAlpha = b.srcAlpha, o.dstAlpha = b.dstAlpha;
        memcpy(o.constant, d.blendColor, sizeof o.constant);
        j->written |= 1u << i;
    }
    for (uint32_t i = 0; i < fs.numInputs; i++) {
        if (!fs.inputs[i].bary || fs.inputs[i].slot < 32) continue;   // (VARYING_SLOT_VAR0)
        j->stride = std::max(j->stride, 4 * (fs.inputs[i].slot - 32u + 1));
    }
    j->stride = std::max(j->stride, j->fs->reach);   // (what the stage says of itself and what its program does are read from one file)
    if (j->stride > kVaryingWords) return refuse(why, std::string(nameOf(fs.k)) + " reads more than " + n(kMaxVaryings) + " varyings");
    j->d = d;
    j->clips = vs.clipMask;
    j->pointSize = d.primitive == Primitive::kPoint && vs.pointSizeRegid != a6xx::kRegidNone;
    j->dual = fs.dualSrcBlend != 0;
    j->writesDepth = (fh.flags & kWritesDepth) != 0;
    j->writesMask = (fh.flags & kWritesSampleMask) != 0;
    j->fetchesTarget = (fh.flags & kReadsTarget) != 0;
    j->perSample = p->samples > 1 && (fh.flags & kPerSample) != 0;
    // (a colour's class is the stage's own word for it: 0, floats; the alpha of integers is no share of anything)
    uint32_t integers = 0;
    for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
        const uint32_t slot = fs.outputs[k].slot;
        if (slot >= kFragResultData0 && slot < kFragResultData0 + kMaxColorOutputs && fs.outputs[k].element != 0) integers |= 1u << (slot - kFragResultData0);
    }
    j->rasterizes = program.rasterizes;
    j->toCoverage = program.alphaToCoverage && fs.colorRegid[0] != a6xx::kRegidNone && (integers & 1) == 0;
    j->toOne = program.alphaToOne ? j->written & ~integers : 0;
    // tested before the stage runs when that cannot be told from after: or when the stage asks for it
    j->early = (fh.flags & kEarlyTests) != 0 ||
               ((fh.flags & (kHasKill | kHasStores | kWritesDepth | kWritesSampleMask)) == 0 && !j->toCoverage);
    const bool tested = (d.stencil.enabled && p->stencil.data != nullptr) || (p->depth.data != nullptr && (d.depth.compare != 7 || d.depth.write));
    j->onlyColours = !tested && !j->writesDepth && (fh.flags & kHasStores) == 0 && j->counter == nullptr;
    if (j->onlyColours && !j->writesMask && !j->toCoverage && !j->fetchesTarget && !j->dual && (fh.flags & kHasKill) == 0) {
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if ((j->written >> i & 1) && !j->blend[i].on() && j->blend[i].channels == 0xf) j->hides |= 1u << i;
        }
    }
    if (j->name != nullptr) {
        // what decides how fast its pixels are: the colours it writes and the first texture it reads
        std::string more = std::string(j->name) + " [to";
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (j->written >> i & 1) more += " " + n(uint32_t(p->color[i].format)) + (j->blend[i].on() ? "b" : "") + (j->blend[i].channels != 0xf ? "m" + n(j->blend[i].channels) : "");
        }
        const TextureView& t = j->fsEnv.textures[0];
        const SamplerDesc& s = j->fsEnv.samplers[0];
        if (t.data != nullptr) {
            more += " from " + n(uint32_t(t.format)) + " " + n(t.width) + "x" + n(t.height) + " type " + n(uint32_t(t.type)) + " levels " + n(t.levels) + " filter " + n(s.minFilter) +
                    n(s.magFilter) + n(s.mipFilter) + " address " + n(s.sAddress) + n(s.tAddress);
        }
        j->name = s_->keep(more + (tested ? " tested]" : "]"));
    }
    if (!joins) {
        endPass();
        std::copy(at, at + kMaxColorOutputs + 2, s_->places);
        s_->open = p;
        s_->jobs.push_back([p] { p->run(); });
        *opened = true;
    }
    s_->open->stores |= ((fh.flags | j->vs->header().flags) & kHasStores) != 0;
    s_->open->draws.push_back(std::move(j));   // (one no pixel can come of too: its vertices may write, its count start at 0)
    return true;
}

void Recorder::append(engine::Recorder& from) {
    Recorder& other = static_cast<Recorder&>(from);
    endPass();
    other.endPass();
    for (auto& job : other.s_->jobs) s_->jobs.push_back(std::move(job));
    other.s_->jobs.clear();
}

void Recorder::run() {
    endPass();
    for (auto& job : s_->jobs) {
        job();
        job = nullptr;   // (its memory back before the next one's)
    }
    s_->jobs.clear();
}

}  // namespace arcturus::engine::cpu

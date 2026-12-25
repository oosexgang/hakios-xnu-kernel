// What a command buffer of the processor's queue records, and how it is run: draws in tiles, clears, copies, dispatches.
//
// SPDX-License-Identifier: MIT
//
// A pass is run in two steps. First each draw's vertices, in batches of 32 on every worker, clipped and set up as
// triangles, each listed in the tiles of 64 x 64 pixels it reaches. Then the tiles, each by one worker, its triangles in
// the order they were drawn: coverage in blocks of 8 x 4 pixels (32 lanes), the depth and stencil tests, the fragment
// stage over eight quads at a time, the blend. Two tiles share no pixel, so nothing is locked.
//
// Positions are snapped to 1/256 of a pixel and the edges are whole numbers, so two triangles that share an edge cover
// each pixel along it once. Rules not Metal's own are its neighbours': a sample on an edge belongs to the triangle whose
// top or left edge that is; the first vertex provokes.
#include <time.h>
#include <mutex>
#include <set>
#include <string>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>

#include "core/compute.hpp"
#include "cpu/cpu.hpp"
#include "core/half.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"
#include "core/texel.hpp"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace arcturus::engine::cpu {

namespace {

typedef float __attribute__((may_alias)) f32;
typedef uint32_t Lanes[kLanes];

#define LANES for (uint32_t i = 0; i < kLanes; i++)

constexpr uint32_t kTile = 64, kBlockW = 8, kBlockH = 4;
constexpr uint32_t kSub = 256;                       // the steps of a pixel a position is snapped to
constexpr float kGuard = 16384.0f;                   // a triangle reaching further than this from the window is clipped to it
constexpr uint32_t kAttributeLanes = 4 * kMaxVertexAttributes;
constexpr uint32_t kVaryingWords = 4 * kMaxVaryings;

using refusal::n;
using refusal::refuse;
inline float floatOf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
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

const char* dimOf(const KernelTexture& t) {
    static const char* const kNames[] = {"no", "a 1D", "a 2D", "a 3D", "a cube", "a 2D multisample"};
    return t.dim < 6 ? kNames[t.dim] : "an unknown";
}

// NULLS: a slot with nothing bound reads the null texture (zeros), as a draw's does
bool bindTextures(const Kernel& k, const Bindings& b, bool nulls, Environment* env, std::string* why) {
    const std::string name = nameOf(k);
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        const KernelTexture& t = k.textures[i];
        if (t.kind == kTexNone || t.fbTarget != 0) continue;
        const uint32_t of = t.kind == kTexImage && t.levelOf != 0 ? t.levelOf - 1u : i;
        const Texture* x = of < b.textures.size() ? b.textures[of] : nullptr;
        if (t.isNull || (b.nullMask >> i & 1) != 0) continue;   // (an empty view: zeros)
        if (x == nullptr) {
            if (nulls) continue;
            return refuse(why, name + ": no texture bound at index " + n(of));
        }
        if (!x->isShaped(t)) {
            return refuse(why, name + " reads texture " + n(of) + " as " + dimOf(t) + (t.isArray ? " array" : "") + " texture, and it is of type " + n(uint32_t(x->type())));
        }
        if (t.element != x->info().element) {
            return refuse(why, name + " reads texture " + n(of) + ", a " + x->info().name + ", as a texture of another kind of number");
        }
        if (t.kind == kTexImage && t.write && (x->usage() & kTextureUsageWrite) == 0) {
            return refuse(why, "texture " + n(of) + " was made without shader-write usage; " + name + " writes it");
        }
        if (!formatServed(x->format())) {
            return refuse(why, name + " reads texture " + n(of) + ", a " + x->info().name + ": the processor has no decoder for it");
        }
        if (x->contents() == nullptr) return refuse(why, "texture " + n(of) + "'s memory is mapped nowhere in this process");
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

struct Target {
    uint8_t* data = nullptr;       // the level and slice drawn into; nullptr: none
    uint64_t pitch = 0;
    PixelFormat format = PixelFormat::kRGBA8Unorm;
    uint32_t bpp = 0, width = 0, height = 0;
    ColorRange range = ColorRange::kFloat;
    uint32_t bytes = 0;            // bytesOf(format)
};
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

struct Blit {
    Target src, dst;
    render::BlitRect s, d;
    uint32_t samples = 1, rotation = 0, blockW = 1, blockH = 1;
    bool linear = false, average = false;
};

void runRows(uint32_t height, uint64_t rowBytes, const std::function<void(uint32_t)>& row) {
    const uint32_t rows = uint32_t(std::max<uint64_t>(1, (1 << 17) / std::max<uint64_t>(rowBytes, 1))), parts = (height + rows - 1) / rows;
    parallel(parts, [&](uint32_t part, uint32_t) {
        for (uint32_t y = part * rows; y < std::min(height, (part + 1) * rows); y++) row(y);
    });
}

void runBlit(const Blit& b) {
    const uint32_t bpp = b.dst.bpp;
    auto from = [&](uint32_t x, uint32_t y) { return b.src.data + y * b.src.pitch + uint64_t(x) * bpp; };
    auto to = [&](uint32_t x, uint32_t y) { return b.dst.data + y * b.dst.pitch + uint64_t(x) * bpp; };
    const bool scaled = b.rotation == 0 && (b.s.w != b.d.w || b.s.h != b.d.h);
    if (b.samples > 1) {
        // a resolve: the mean of a pixel's samples, of linear values, or its first where the numbers are whole
        runRows(b.d.h, uint64_t(b.d.w) * bpp * b.samples, [&](uint32_t y) {
            for (uint32_t x = 0; x < b.d.w; x += kLanes) {
                const uint32_t count = std::min(kLanes, b.d.w - x), mask = count == kLanes ? ~0u : (1u << count) - 1;
                float sum[4][kLanes] = {};
                uint32_t v[4][kLanes] = {};
                uint64_t at[kLanes] = {};
                for (uint32_t k = 0; k < (b.average ? b.samples : 1); k++) {
                    for (uint32_t i = 0; i < count; i++) at[i] = (uint64_t(b.s.x + x + i) * b.samples + k) * bpp;
                    decodeTexels(b.src.format, from(0, b.s.y + y), at, mask, v);
                    if (!b.average) break;
                    for (uint32_t c = 0; c < 4; c++) LANES sum[c][i] += reinterpret_cast<const f32*>(v[c])[i];
                }
                const float share = 1.0f / float(b.samples);
                if (b.average) {
                    for (uint32_t c = 0; c < 4; c++) LANES reinterpret_cast<f32*>(v[c])[i] = sum[c][i] * share;
                }
                for (uint32_t i = 0; i < count; i++) at[i] = uint64_t(i) * bpp;
                encodeTexels(b.src.format, to(b.d.x + x, b.d.y + y), at, mask, v);
            }
        });
        return;
    }
    if (!scaled && b.rotation == 0) {
        const uint32_t w = (b.d.w + b.blockW - 1) / b.blockW, h = (b.d.h + b.blockH - 1) / b.blockH;
        runRows(h, uint64_t(w) * bpp, [&](uint32_t y) {
            memmove(to(b.d.x / b.blockW, b.d.y / b.blockH + y), from(b.s.x / b.blockW, b.s.y / b.blockH + y), uint64_t(w) * bpp);
        });
        return;
    }
    if (!b.linear || !scaled) {
        // where each pixel comes from: turned (0, 90, 180, 270 degrees, mirrored across, mirrored down) or the nearest
        runRows(b.d.h, uint64_t(b.d.w) * bpp, [&](uint32_t y) {
            uint8_t* out = to(b.d.x, b.d.y + y);
            for (uint32_t x = 0; x < b.d.w; x++, out += bpp) {
                uint32_t u, v;
                switch (b.rotation) {
                case 1: u = y, v = b.s.h - 1 - x; break;
                case 2: u = b.s.w - 1 - x, v = b.s.h - 1 - y; break;
                case 3: u = b.s.w - 1 - y, v = x; break;
                case 4: u = b.s.w - 1 - x, v = y; break;
                case 5: u = x, v = b.s.h - 1 - y; break;
                default:
                    u = uint32_t((uint64_t(2 * x + 1) * b.s.w) / (2 * uint64_t(b.d.w)));
                    v = uint32_t((uint64_t(2 * y + 1) * b.s.h) / (2 * uint64_t(b.d.h)));
                    break;
                }
                memcpy(out, from(b.s.x + u, b.s.y + v), bpp);
            }
        });
        return;
    }
    const float sx = float(b.s.w) / float(b.d.w), sy = float(b.s.h) / float(b.d.h);
    runRows(b.d.h, uint64_t(b.d.w) * bpp * 4, [&](uint32_t y) {
        const float fy = (float(y) + 0.5f) * sy - 0.5f, y0 = std::floor(fy), wy = fy - y0;
        const int32_t last = int32_t(b.s.h) - 1;
        const uint32_t rows[2] = {uint32_t(std::clamp(int32_t(y0), 0, last)), uint32_t(std::clamp(int32_t(y0) + 1, 0, last))};
        for (uint32_t x = 0; x < b.d.w; x += kLanes) {
            const uint32_t count = std::min(kLanes, b.d.w - x), mask = count == kLanes ? ~0u : (1u << count) - 1;
            uint64_t at[2][kLanes] = {};
            float wx[kLanes] = {}, sum[4][kLanes] = {};
            for (uint32_t i = 0; i < count; i++) {
                const float fx = (float(x + i) + 0.5f) * sx - 0.5f, x0 = std::floor(fx);
                wx[i] = fx - x0;
                for (int32_t k = 0; k < 2; k++) at[k][i] = uint64_t(b.s.x + uint32_t(std::clamp(int32_t(x0) + k, 0, int32_t(b.s.w) - 1))) * bpp;
            }
            uint32_t v[4][kLanes] = {};
            for (uint32_t r = 0; r < 2; r++) {
                for (uint32_t k = 0; k < 2; k++) {
                    decodeTexels(b.src.format, from(0, b.s.y + rows[r]), at[k], mask, v);
                    const float down = r ? wy : 1 - wy;
                    for (uint32_t c = 0; c < 4; c++) {
                        const f32* f = reinterpret_cast<const f32*>(v[c]);
                        LANES sum[c][i] += f[i] * down * (k ? wx[i] : 1 - wx[i]);
                    }
                }
            }
            memcpy(v, sum, sizeof v);
            for (uint32_t i = 0; i < count; i++) at[0][i] = uint64_t(i) * bpp;
            encodeTexels(b.src.format, to(b.d.x + x, b.d.y + y), at[0], mask, v);
        }
    });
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

// --- vertices --------------------------------------------------------------------------------------------------------------------------

enum class Number : uint8_t { kUint, kSint, kUnorm, kSnorm, kFloat };
struct Fetch {
    uint32_t location;
    Number number;
    uint8_t bits, channels;
    bool bgra, perInstance;
    uint32_t stride, offset, rate;
    BufferView from;
};
bool describe(VertexFormat f, Fetch* out) {
    using V = VertexFormat;
    auto is = [&](Number number, uint32_t bits, uint32_t channels) { out->number = number, out->bits = uint8_t(bits), out->channels = uint8_t(channels); return true; };
    const uint32_t v = uint32_t(f);
    // (MTLVertexFormat counts in runs: 2 to 4 channels of each kind, then the single ones)
    static const struct { V first; Number number; uint8_t bits; } kRuns[] = {
        {V::kUChar2, Number::kUint, 8}, {V::kChar2, Number::kSint, 8}, {V::kUChar2Normalized, Number::kUnorm, 8}, {V::kChar2Normalized, Number::kSnorm, 8},
        {V::kUShort2, Number::kUint, 16}, {V::kShort2, Number::kSint, 16}, {V::kUShort2Normalized, Number::kUnorm, 16}, {V::kShort2Normalized, Number::kSnorm, 16},
        {V::kHalf2, Number::kFloat, 16}, {V::kFloat2, Number::kFloat, 32}, {V::kInt2, Number::kSint, 32}, {V::kUInt2, Number::kUint, 32}};
    for (const auto& r : kRuns) {
        if (v >= uint32_t(r.first) && v < uint32_t(r.first) + 3) return is(r.number, r.bits, 2 + v - uint32_t(r.first));
    }
    switch (f) {
    case V::kUChar4Normalized_BGRA: out->bgra = true; return is(Number::kUnorm, 8, 4);
    case V::kUChar: return is(Number::kUint, 8, 1);
    case V::kChar: return is(Number::kSint, 8, 1);
    case V::kUCharNormalized: return is(Number::kUnorm, 8, 1);
    case V::kCharNormalized: return is(Number::kSnorm, 8, 1);
    case V::kUShort: return is(Number::kUint, 16, 1);
    case V::kShort: return is(Number::kSint, 16, 1);
    case V::kUShortNormalized: return is(Number::kUnorm, 16, 1);
    case V::kShortNormalized: return is(Number::kSnorm, 16, 1);
    case V::kHalf: return is(Number::kFloat, 16, 1);
    case V::kFloat: return is(Number::kFloat, 32, 1);
    case V::kInt: return is(Number::kSint, 32, 1);
    case V::kUInt: return is(Number::kUint, 32, 1);
    default: return false;
    }
}
void fetchAttribute(const Fetch& f, const uint32_t* element, uint32_t count, uint32_t (*out)[kLanes]) {
    const bool whole = f.number == Number::kUint || f.number == Number::kSint;
    const uint32_t width = f.bits / 8u, bytes = width * f.channels;
    for (uint32_t c = f.channels; c < 4; c++) {
        const uint32_t v = c < 3 ? 0 : whole ? 1 : bitsOf(1.0f);
        LANES out[c][i] = v;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint8_t raw[16] = {};
        const uint64_t at = uint64_t(element[i]) * f.stride + f.offset;
        if (at <= f.from.bytes && bytes <= f.from.bytes - at) memcpy(raw, f.from.data + at, bytes);   // (past the end: zeros)
        for (uint32_t c = 0; c < f.channels; c++) {
            uint32_t v = 0;
            memcpy(&v, raw + c * width, width);
            const int32_t s = f.bits == 32 ? int32_t(v) : int32_t(v << (32 - f.bits)) >> (32 - f.bits);
            switch (f.number) {
            case Number::kUint: break;
            case Number::kSint: v = uint32_t(s); break;
            case Number::kUnorm: v = bitsOf(float(v) / float((1u << f.bits) - 1)); break;
            case Number::kSnorm: v = bitsOf(std::max(float(s) / float((1u << (f.bits - 1)) - 1), -1.0f)); break;
            case Number::kFloat: if (f.bits == 16) v = bitsOf(half::toFloat(v)); break;
            }
            out[f.bgra && c < 3 ? 2 - c : c][i] = v;
        }
    }
}

// --- a draw ------------------------------------------------------------------------------------------------------------------------------

struct Blend {
    uint32_t channels = 0xf;       // R 1, G 2, B 4, A 8
    bool on = false;
    ColorBlend how;
};

// a triangle (or a point's square) ready for the tiles
struct Tri {
    int64_t c[3];                  // the edges: a * x + b * y + c in the steps of a pixel, 0 or more inside
    int32_t a[3], b[3];
    int32_t x0, y0, x1, y1;        // the pixels it may reach, x1 and y1 past the last
    float ox, oy;                  // the first vertex in the window, and what the other two's shares gain a pixel right and down
    float l1x, l1y, l2x, l2y;
    float z[3], w[3];              // depth; 1 / w
    const float* at[3];
    const float* flat;
    float square;                  // a point's side; 0 for a triangle
    uint32_t primitive;
    bool front, level;             // level: every 1 / w the same, so nothing to correct for
};

struct Piece {                     // what one worker made of a run of a draw's primitives
    std::vector<Tri> tris;
    std::deque<std::vector<float>> made;   // the varyings of the vertices clipping made
};

struct DrawJob {
    std::shared_ptr<const Code> vs, fs;
    const char* name = nullptr;    // the program's, kept with its code (State::names)
    Environment vsEnv, fsEnv;
    std::vector<Fetch> fetches;
    Draw d;
    BufferView indices, arguments;
    uint8_t* counter = nullptr;    // the visibility result's 64-bit word
    Blend blend[kMaxColorOutputs];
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
    std::vector<float> position, distances, sizes, varyings;
    std::vector<uint32_t> primitives;              // the vertices of each, SIDES a primitive
    std::vector<Piece> pieces;
    uint32_t perInstance = 0;                      // the vertices shaded an instance

    bool geometry();               // false: nothing of it can be seen
    void shade(uint32_t instances, const std::vector<uint32_t>& vertices, uint32_t firstVertex, uint32_t vertexCount, uint32_t baseVertex, uint32_t baseInstance);
    void setUp(uint32_t from, uint32_t to, uint32_t sides, uint32_t count, Piece* out) const;
    void clipped(Piece* out, const float* const p[3], const float* const dist[3], const float* const at[3], const float* flat, uint32_t primitive, bool line) const;
    // (LINE: half of a line's thin rectangle, which faces as FRONT says; a triangle's facing is its own)
    void triangle(Piece* out, const float w[3][4], const float* const at[3], const float* flat, uint32_t primitive, bool line, bool front = true) const;
    float biasOf(const Tri& t) const;
    void line(Piece* out, const float* p, const float* q, const float* const at[2], uint32_t primitive) const;
    void lineBetween(Piece* out, const float a[4], const float b[4], const float* const at[2], const float* flat, uint32_t primitive, bool front) const;
    void outline(Piece* out, const float (*w)[4], const float* const* at, uint32_t count, const float* flat, uint32_t primitive) const;
    void point(Piece* out, const float* p, float size, const float* at, uint32_t primitive) const;
    void window(const float* p, float w[4]) const;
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

void DrawJob::shade(uint32_t instances, const std::vector<uint32_t>& vertices, uint32_t firstVertex, uint32_t vertexCount, uint32_t baseVertex,
                    uint32_t baseInstance) {
    const ProgramHeader& h = vs->header();
    const uint64_t total = uint64_t(instances) * vertexCount;
    position.resize(4 * total);
    if (pointSize) sizes.resize(total);
    if (clips != 0) distances.resize(8 * total);
    varyings.resize(stride * total);
    const uint64_t batches = (total + kLanes - 1) / kLanes;
    const uint32_t share = 4;
    parallel(uint32_t((batches + share - 1) / share), [&](uint32_t part, uint32_t) {
        VertexRoom& room = vertexRoom();
        uint32_t* slots = room.slots.take(size_t(h.slots) * kLanes);
        auto* systems = reinterpret_cast<uint32_t (*)[kLanes]>(room.systems.take(size_t(kSystemCount) * kLanes));
        auto* attributes = reinterpret_cast<uint32_t (*)[kLanes]>(room.attributes.take(size_t(kAttributeLanes) * kLanes));
        auto* outputs = reinterpret_cast<uint32_t (*)[kLanes]>(room.outputs.take(size_t(kMaxOutputs) * kLanes));
        Batch x;
        x.words = vs->words.data();
        x.slots = slots;
        x.env = &vsEnv;
        x.scratch = room.scratch.take(size_t(h.scratchBytes) * kLanes + 64);
        x.system = systems;
        x.attributes = attributes;
        x.outputs = outputs;
        if (room.serial != serial) {
            memset(systems, 0, sizeof(uint32_t) * kSystemCount * kLanes);
            memset(outputs, 0, sizeof(uint32_t) * kMaxOutputs * kLanes);
            LANES systems[kSysBaseVertex][i] = baseVertex;
            LANES systems[kSysFirstVertex][i] = baseVertex;
            LANES systems[kSysBaseInstance][i] = baseInstance;
            LANES systems[kSysLane][i] = i;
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
                vertex[i] = vertices.empty() ? firstVertex + v : vertices[v] + baseVertex;
                instance[i] = uint32_t(at / vertexCount);
            }
            memcpy(systems[kSysVertexId], vertex, sizeof vertex);
            memcpy(systems[kSysInstanceId], instance, sizeof instance);
            for (const Fetch& f : fetches) {
                if (!f.perInstance) {
                    fetchAttribute(f, vertex, count, attributes + 4 * f.location);
                    continue;
                }
                uint32_t step[kLanes] = {};
                for (uint32_t i = 0; i < count; i++) step[i] = baseInstance + instance[i] / f.rate;
                fetchAttribute(f, step, count, attributes + 4 * f.location);
            }
            x.active = x.covered = count == kLanes ? ~0u : (1u << count) - 1;
            start(x);
            while (run(x)) {}
            for (uint32_t i = 0; i < count; i++) {
                for (uint32_t c = 0; c < 4; c++) position[4 * (first + i) + c] = floatOf(outputs[kOutPosition + c][i]);
                if (pointSize) sizes[first + i] = floatOf(outputs[kOutPointSize][i]);
                for (uint32_t c = 0; c < 8 && clips != 0; c++) distances[8 * (first + i) + c] = floatOf(outputs[kOutClip + c][i]);
            }
            uint32_t* v = reinterpret_cast<uint32_t*>(varyings.data()) + first * stride;
            for (uint32_t c = 0; c < stride; c++) {
                const uint32_t* from = outputs[kOutVaryings + c];
                for (uint32_t i = 0; i < count; i++) v[i * stride + c] = from[i];
            }
        }
    });
}

bool DrawJob::geometry() {
    pieces.clear();
    primitives.clear();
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

    std::vector<uint32_t> index, vertices;   // the vertices as drawn; those to shade, each once
    const uint32_t restart = d.indexType == 0 ? 0xffffu : ~0u;
    uint32_t vertexCount = count;
    if (indexed) {
        index.resize(count);
        const uint64_t have = indices.bytes / (d.indexType == 0 ? 2 : 4);
        uint32_t low = ~0u, high = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t v = 0;
            if (indexFrom + i < have) {
                if (d.indexType == 0) {
                    uint16_t s;
                    memcpy(&s, indices.data + 2 * (indexFrom + i), 2);
                    v = s;
                } else {
                    memcpy(&v, indices.data + 4 * (indexFrom + i), 4);
                }
            }
            index[i] = v;
            if (v != restart) low = std::min(low, v), high = std::max(high, v);
        }
        if (low > high) return false;
        const uint64_t range = uint64_t(high) - low + 1;
        if (range <= 1024 + 8 * uint64_t(count)) {
            std::vector<uint32_t> place(range, ~0u);
            for (uint32_t& v : index) {
                if (v == restart) continue;
                uint32_t& p = place[v - low];
                if (p == ~0u) p = uint32_t(vertices.size()), vertices.push_back(v);
                v = p;
            }
        } else {
            std::unordered_map<uint32_t, uint32_t> place;
            for (uint32_t& v : index) {
                if (v == restart) continue;
                const auto [it, fresh] = place.emplace(v, uint32_t(vertices.size()));
                if (fresh) vertices.push_back(v);
                v = it->second;
            }
        }
        vertexCount = uint32_t(vertices.size());
    }
    if (uint64_t(vertexCount) * instances > (1u << 28)) return false;

    if (!rasterizes) {
        shade(instances, vertices, first, vertexCount, indexed ? baseVertex : first, baseInstance);
        return false;
    }

    // the primitives: the provoking vertex first, the strip's odd triangles turned back round
    const uint32_t sides = d.primitive == Primitive::kPoint ? 1 : d.primitive == Primitive::kLine || d.primitive == Primitive::kLineStrip ? 2 : 3;
    const bool strip = d.primitive == Primitive::kLineStrip || d.primitive == Primitive::kTriangleStrip;
    uint32_t held[2] = {}, run = 0;
    primitives.reserve(strip ? size_t(count) * sides : count);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t v = indexed ? index[i] : i;
        // (an index is a place among the vertices now, and no draw has enough of them for a place to be the restart's value)
        if (indexed && v == restart) {
            run = 0;
            continue;
        }
        if (run + 1 < sides) {
            held[run++] = v;
            continue;
        }
        if (sides == 1) {
            primitives.push_back(v);
            continue;
        }
        if (sides == 2) {
            primitives.push_back(held[0]), primitives.push_back(v);
            held[0] = v;
        } else {
            const bool odd = strip && (run & 1) != 0;   // (run counts the vertices before this one: 2 for the first triangle)
            primitives.push_back(held[0]);
            primitives.push_back(odd ? v : held[1]);
            primitives.push_back(odd ? held[1] : v);
            held[0] = held[1], held[1] = v;
        }
        run = strip ? run + 1 : 0;
    }
    const uint32_t each = uint32_t(primitives.size() / sides);
    // (as many as can be counted, and set up in a time anybody waits for: an index buffer may name few vertices many times over)
    if (each == 0 || uint64_t(each) * instances > (1u << 28)) return false;

    shade(instances, vertices, first, vertexCount, indexed ? baseVertex : first, baseInstance);

    perInstance = vertexCount;
    const uint64_t total = uint64_t(each) * instances;
    constexpr uint32_t kShare = 1024;
    pieces.resize(size_t((total + kShare - 1) / kShare));
    parallel(uint32_t(pieces.size()), [&](uint32_t i, uint32_t) {
        setUp(uint32_t(i * uint64_t(kShare)), uint32_t(std::min<uint64_t>(total, (i + 1ull) * kShare)), sides, each, &pieces[i]);
    });
    return true;
}

// clip space to the window: x and y in pixels from the top left, depth, 1 / w
void DrawJob::window(const float* p, float w[4]) const {
    const float r = 1.0f / p[3];
    const Viewport& v = d.viewport;
    w[0] = float(v.x + v.width * 0.5) + p[0] * r * float(v.width * 0.5);
    w[1] = float(v.y + v.height * 0.5) - p[1] * r * float(v.height * 0.5);
    w[2] = float(v.znear) + p[2] * r * float(v.zfar - v.znear);
    w[3] = r;
}

void DrawJob::setUp(uint32_t from, uint32_t to, uint32_t sides, uint32_t count, Piece* out) const {
    out->tris.reserve(to - from);
    const float gx = float(kGuard / (d.viewport.width * 0.5)), gy = float(kGuard / (d.viewport.height * 0.5));
    for (uint32_t i = from; i < to; i++) {
        const uint32_t instance = i / count, primitive = i % count;
        const float *p[3] = {}, *at[3] = {}, *dist[3] = {};
        uint32_t all = ~0u, any = 0;   // the planes every vertex lies outside of, and those one does
        uint64_t v = 0;
        for (uint32_t k = 0; k < sides; k++) {
            v = uint64_t(instance) * perInstance + primitives[size_t(primitive) * sides + k];
            p[k] = &position[4 * v];
            at[k] = varyings.data() + v * stride;
            dist[k] = clips != 0 ? &distances[8 * v] : nullptr;
            const float x = p[k][0], y = p[k][1], z = p[k][2], w = p[k][3];
            uint32_t o = 0;
            // (each asked as "is it inside", so that a NaN is outside)
            if (!(x >= -w)) o |= 1;
            if (!(x <= w)) o |= 2;
            if (!(y >= -w)) o |= 4;
            if (!(y <= w)) o |= 8;
            if (!(z >= 0) && !d.depthClamp) o |= 16;
            if (!(z <= w) && !d.depthClamp) o |= 32;
            if (!(w > 0)) o |= 64;
            if (!(std::fabs(x) <= w * gx && std::fabs(y) <= w * gy)) o |= 128;
            for (uint32_t c = 0; c < 8 && clips != 0; c++) {
                if ((clips >> c & 1) && !(dist[k][c] >= 0)) o |= 256u << c;
            }
            all &= o, any |= o;
        }
        if (sides == 1) {
            // a point is there while its centre is in front of the eye and between the depths, however far it reaches
            if ((any & ~(1u | 2 | 4 | 8 | 128)) == 0) point(out, p[0], pointSize ? sizes[v] : 1.0f, at[0], primitive);
            continue;
        }
        if ((all & ~128u) != 0) continue;
        if (sides == 2) {
            // a line, cut where it leaves what can be seen: its two ends' shares, then a thin rectangle
            float ends[2] = {0, 1};
            bool seen = true;
            auto cut = [&](float a, float b) {          // the values at the ends of what must be 0 or more
                if (a >= 0 && b >= 0) return;
                if (!(a >= 0) && !(b >= 0)) { seen = false; return; }
                const float s = a / (a - b);
                if (a < 0) ends[0] = std::max(ends[0], s);
                else ends[1] = std::min(ends[1], s);
            };
            if ((any & ~(1u | 2 | 4 | 8)) != 0) {
                if (!d.depthClamp) cut(p[0][2], p[1][2]), cut(p[0][3] - p[0][2], p[1][3] - p[1][2]);
                cut(p[0][3] - 1e-6f, p[1][3] - 1e-6f);
                cut(p[0][3] * gx - p[0][0], p[1][3] * gx - p[1][0]);
                cut(p[0][3] * gx + p[0][0], p[1][3] * gx + p[1][0]);
                cut(p[0][3] * gy - p[0][1], p[1][3] * gy - p[1][1]);
                cut(p[0][3] * gy + p[0][1], p[1][3] * gy + p[1][1]);
                for (uint32_t c = 0; c < 8; c++) {
                    if (clips >> c & 1) cut(dist[0][c], dist[1][c]);
                }
                if (!seen || !(ends[0] < ends[1])) continue;
            }
            if (ends[0] == 0 && ends[1] == 1) {
                line(out, p[0], p[1], at, primitive);
                continue;
            }
            float q[2][4];
            const float* made[2];
            for (uint32_t e = 0; e < 2; e++) {
                for (uint32_t c = 0; c < 4; c++) q[e][c] = p[0][c] + (p[1][c] - p[0][c]) * ends[e];
                std::vector<float>& m = out->made.emplace_back(stride);
                for (uint32_t c = 0; c < stride; c++) m[c] = at[0][c] + (at[1][c] - at[0][c]) * ends[e];
                made[e] = m.data();
            }
            line(out, q[0], q[1], made, primitive);
            for (size_t k = out->tris.size(); k > 0 && out->tris[k - 1].primitive == primitive && out->tris[k - 1].flat == made[0]; k--) out->tris[k - 1].flat = at[0];
            continue;
        }
        if ((any & ~(1u | 2 | 4 | 8)) != 0) {
            clipped(out, p, dist, at, at[0], primitive, false);
            continue;
        }
        float w[3][4];
        for (uint32_t k = 0; k < 3; k++) window(p[k], w[k]);
        if (d.outlined) outline(out, w, at, 3, at[0], primitive);
        else triangle(out, w, at, at[0], primitive, false);
    }
}

// a triangle that leaves the depth range, the guard band or a clip distance: cut plane by plane, and the polygon that is
// left as a fan. A vertex made on the way is a mix of the three, kept as how much of each.
void DrawJob::clipped(Piece* out, const float* const p[3], const float* const dist[3], const float* const at[3], const float* flat, uint32_t primitive,
                      bool line) const {
    struct Corner {
        float share[3];
    };
    Corner poly[2][3 + 16] = {{{{1, 0, 0}}, {{0, 1, 0}}, {{0, 0, 1}}}};
    uint32_t count = 3, now = 0;
    auto against = [&](const float value[3]) {
        if (count == 0) return;
        const Corner* in = poly[now];
        Corner* to = poly[now ^= 1];
        uint32_t made = 0;
        auto of = [&](const Corner& c) { return c.share[0] * value[0] + c.share[1] * value[1] + c.share[2] * value[2]; };
        for (uint32_t i = 0; i < count; i++) {
            const Corner &a = in[i], &b = in[(i + 1) % count];
            const float va = of(a), vb = of(b);
            const bool ina = va >= 0, inb = vb >= 0;
            if (ina) to[made++] = a;
            if (ina != inb) {
                // (from the inside end always, so that the neighbour across the edge makes the same vertex)
                const Corner &s = ina ? a : b, &e = ina ? b : a;
                const float vs = ina ? va : vb, ve = ina ? vb : va, u = vs / (vs - ve);
                for (uint32_t k = 0; k < 3; k++) to[made].share[k] = s.share[k] + (e.share[k] - s.share[k]) * u;
                made++;
            }
        }
        count = made;
    };
    const float gx = float(kGuard / (d.viewport.width * 0.5)), gy = float(kGuard / (d.viewport.height * 0.5));
    float v[3];
    auto plane = [&](auto f) {
        for (uint32_t k = 0; k < 3; k++) v[k] = f(p[k]);
        if (!(v[0] >= 0 && v[1] >= 0 && v[2] >= 0)) against(v);
    };
    plane([](const float* q) { return q[3] - 1e-6f; });
    if (!d.depthClamp) {
        plane([](const float* q) { return q[2]; });
        plane([](const float* q) { return q[3] - q[2]; });
    }
    plane([&](const float* q) { return q[3] * gx - q[0]; });
    plane([&](const float* q) { return q[3] * gx + q[0]; });
    plane([&](const float* q) { return q[3] * gy - q[1]; });
    plane([&](const float* q) { return q[3] * gy + q[1]; });
    for (uint32_t c = 0; c < 8 && clips != 0; c++) {
        if ((clips >> c & 1) == 0) continue;
        for (uint32_t k = 0; k < 3; k++) v[k] = dist[k][c];
        if (!(v[0] >= 0 && v[1] >= 0 && v[2] >= 0)) against(v);
    }
    if (count < 3) return;
    const Corner* in = poly[now];
    float w[3 + 16][4];
    const float* from[3 + 16];
    for (uint32_t i = 0; i < count; i++) {
        const float* s = in[i].share;
        const float* same = nullptr;
        for (uint32_t k = 0; k < 3; k++) {
            if (s[k] == 1.0f) same = at[k];
        }
        float q[4];
        for (uint32_t c = 0; c < 4; c++) q[c] = p[0][c] * s[0] + p[1][c] * s[1] + p[2][c] * s[2];
        window(q, w[i]);
        if (same == nullptr) {
            std::vector<float>& m = out->made.emplace_back(stride);
            for (uint32_t c = 0; c < stride; c++) m[c] = at[0][c] * s[0] + at[1][c] * s[1] + at[2][c] * s[2];
            same = m.data();
        }
        from[i] = same;
    }
    if (d.outlined) return outline(out, w, from, count, flat, primitive);
    for (uint32_t i = 1; i + 1 < count; i++) {
        float t[3][4];
        memcpy(t[0], w[0], sizeof t[0]), memcpy(t[1], w[i], sizeof t[1]), memcpy(t[2], w[i + 1], sizeof t[2]);
        const float* const a[3] = {from[0], from[i], from[i + 1]};
        triangle(out, t, a, flat, primitive, line);
    }
}

// what the draw's depth bias comes to over T (DepthBias): the constant's step is that of a 32-bit float as large as the
// triangle's largest depth, the last of its 23 bits
float DrawJob::biasOf(const Tri& t) const {
    const float d1 = t.z[1] - t.z[0], d2 = t.z[2] - t.z[0];
    const float slope = std::max(std::fabs(d1 * t.l1x + d2 * t.l2x), std::fabs(d1 * t.l1y + d2 * t.l2y));
    const float most = std::max({std::fabs(t.z[0]), std::fabs(t.z[1]), std::fabs(t.z[2])});
    const float step = std::ldexp(1.0f, (most > 0 ? std::max(std::ilogb(most), -126) : -126) - 23);
    const float by = d.bias.constant * step + d.bias.slope * slope;
    return d.bias.clamp > 0 ? std::min(by, d.bias.clamp) : d.bias.clamp < 0 ? std::max(by, d.bias.clamp) : by;
}

// the edges of a polygon of COUNT corners, a triangle or what clipping left of one, each a line; the polygon's facing
// and its depth bias are theirs
void DrawJob::outline(Piece* out, const float (*w)[4], const float* const* at, uint32_t count, const float* flat, uint32_t primitive) const {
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
    if (!(area != 0) || best == 0) return;
    const bool front = (area > 0) == (d.winding == 0);
    if ((d.cullMode == 1 && front) || (d.cullMode == 2 && !front)) return;
    const float by = d.bias.any() ? biasOf(t) : 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t j = (i + 1) % count;
        float a[4], b[4];
        memcpy(a, w[i], sizeof a), memcpy(b, w[j], sizeof b);
        a[2] += by, b[2] += by;
        const float* const ends[2] = {at[i], at[j]};
        lineBetween(out, a, b, ends, flat, primitive, front);
    }
}

void DrawJob::triangle(Piece* out, const float w[3][4], const float* const at[3], const float* flat, uint32_t primitive, bool line, bool facing) const {
    int64_t x[3], y[3];
    for (uint32_t k = 0; k < 3; k++) {
        if (!(std::fabs(w[k][0]) <= 2 * kGuard + 65536 && std::fabs(w[k][1]) <= 2 * kGuard + 65536)) return;
        x[k] = llrintf(w[k][0] * float(kSub)), y[k] = llrintf(w[k][1] * float(kSub));
    }
    // (y runs down: a positive area is clockwise as the eye sees it)
    const int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    if (area == 0) return;
    const bool front = line ? facing : (area > 0) == (d.winding == 0);
    if (!line && ((d.cullMode == 1 && front) || (d.cullMode == 2 && !front))) return;
    Tri t;
    // the pixels whose centres the bounds can hold (a sample may lie half a pixel off its centre)
    const int64_t lx = std::min({x[0], x[1], x[2]}), hx = std::max({x[0], x[1], x[2]}), ly = std::min({y[0], y[1], y[2]}), hy = std::max({y[0], y[1], y[2]});
    t.x0 = std::max(int32_t(sx0), int32_t(lx >> 8)), t.y0 = std::max(int32_t(sy0), int32_t(ly >> 8));
    t.x1 = std::min(int32_t(sx1), int32_t(hx >> 8) + 1), t.y1 = std::min(int32_t(sy1), int32_t(hy >> 8) + 1);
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
    if (!line && d.bias.any()) {
        const float by = biasOf(t);
        for (float& z : t.z) z += by;
    }
    t.level = t.w[0] == t.w[1] && t.w[0] == t.w[2];
    t.flat = flat;
    t.square = 0;
    t.primitive = primitive;
    t.front = front;
    out->tris.push_back(t);
}

// one pixel wide, measured across the axis it runs along the least: a pixel a column (or a row)
void DrawJob::line(Piece* out, const float* p, const float* q, const float* const at[2], uint32_t primitive) const {
    float a[4], b[4];
    window(p, a), window(q, b);
    lineBetween(out, a, b, at, at[0], primitive, true);
}

void DrawJob::lineBetween(Piece* out, const float a[4], const float b[4], const float* const at[2], const float* flat, uint32_t primitive, bool front) const {
    const bool flatter = std::fabs(b[0] - a[0]) >= std::fabs(b[1] - a[1]);
    const float ox = flatter ? 0.0f : 0.5f, oy = flatter ? 0.5f : 0.0f;
    const float c[4][4] = {{a[0] - ox, a[1] - oy, a[2], a[3]}, {b[0] - ox, b[1] - oy, b[2], b[3]}, {b[0] + ox, b[1] + oy, b[2], b[3]}, {a[0] + ox, a[1] + oy, a[2], a[3]}};
    float t[3][4];
    memcpy(t[0], c[0], 16), memcpy(t[1], c[1], 16), memcpy(t[2], c[2], 16);
    const float* const one[3] = {at[0], at[1], at[1]};
    triangle(out, t, one, flat, primitive, true, front);
    memcpy(t[1], c[2], 16), memcpy(t[2], c[3], 16);
    const float* const other[3] = {at[0], at[1], at[0]};
    triangle(out, t, other, flat, primitive, true, front);
}

void DrawJob::point(Piece* out, const float* p, float size, const float* at, uint32_t primitive) const {
    float w[4];
    window(p, w);
    size = std::min(std::max(size, 1.0f), 511.0f);   // (Metal's largest point)
    if (!(std::fabs(w[0]) <= kGuard && std::fabs(w[1]) <= kGuard)) return;
    Tri t{};
    t.ox = w[0] - size / 2, t.oy = w[1] - size / 2;
    t.x0 = std::max(int32_t(sx0), int32_t(std::floor(t.ox))), t.y0 = std::max(int32_t(sy0), int32_t(std::floor(t.oy)));
    t.x1 = std::min(int32_t(sx1), int32_t(std::ceil(t.ox + size))), t.y1 = std::min(int32_t(sy1), int32_t(std::ceil(t.oy + size)));
    if (t.x0 >= t.x1 || t.y0 >= t.y1) return;
    for (uint32_t k = 0; k < 3; k++) t.z[k] = w[2], t.w[k] = w[3], t.at[k] = at;
    t.flat = at;
    t.square = size;
    t.primitive = primitive;
    t.front = t.level = true;
    out->tris.push_back(t);
}

// --- the blend ---------------------------------------------------------------------------------------------------------------------------------

// MTLBlendFactor F for channel C
void factor(uint32_t f, uint32_t c, const float* k, const float src[4][kLanes], const float dst[4][kLanes], const float second[4][kLanes], float* __restrict out) {
    switch (f) {
    case 0: LANES out[i] = 0; return;
    case 2: LANES out[i] = src[c][i]; return;
    case 3: LANES out[i] = 1 - src[c][i]; return;
    case 4: LANES out[i] = src[3][i]; return;
    case 5: LANES out[i] = 1 - src[3][i]; return;
    case 6: LANES out[i] = dst[c][i]; return;
    case 7: LANES out[i] = 1 - dst[c][i]; return;
    case 8: LANES out[i] = dst[3][i]; return;
    case 9: LANES out[i] = 1 - dst[3][i]; return;
    case 10: LANES out[i] = c == 3 ? 1.0f : std::min(src[3][i], 1 - dst[3][i]); return;
    case 11: LANES out[i] = k[c]; return;
    case 12: LANES out[i] = 1 - k[c]; return;
    case 13: LANES out[i] = k[3]; return;
    case 14: LANES out[i] = 1 - k[3]; return;
    case 15: LANES out[i] = second[c][i]; return;
    case 16: LANES out[i] = 1 - second[c][i]; return;
    case 17: LANES out[i] = second[3][i]; return;
    case 18: LANES out[i] = 1 - second[3][i]; return;
    default: LANES out[i] = 1; return;
    }
}
// COLOR laid on DST, whose format holds numbers of RANGE; K is the blend colour, SECOND the stage's second colour or nullptr
void blended(const Blend& b, ColorRange range, const float* k, const uint32_t (*color)[kLanes], const uint32_t (*with)[kLanes], const float dst[4][kLanes],
             float out[4][kLanes]) {
    alignas(64) float src[4][kLanes], second[4][kLanes] = {};
    memcpy(src, color, sizeof src);
    if (with != nullptr) memcpy(second, with, sizeof second);
    // (a format of 0 to 1, or -1 to 1, holds what goes into the blend to that, not its result alone)
    if (range == ColorRange::kUnorm || range == ColorRange::kSnorm) {
        const float low = range == ColorRange::kUnorm ? 0.0f : -1.0f;
        for (uint32_t c = 0; c < 4; c++) LANES src[c][i] = std::min(std::max(src[c][i], low), 1.0f);
        if (with != nullptr) {
            for (uint32_t c = 0; c < 4; c++) LANES second[c][i] = std::min(std::max(second[c][i], low), 1.0f);
        }
    }
    const uint32_t rgb = b.how.rgbOp, alpha = b.how.alphaOp;
    auto over = [](uint32_t s, uint32_t d) { return (s == 1 || s == 4) && d == 5; };
    if (rgb == 0 && alpha == 0 && over(b.how.srcRgb, b.how.dstRgb) && over(b.how.srcAlpha, b.how.dstAlpha) && shortWays()) {
        // source over, the colour multiplied by its alpha already or here: what nearly every layer of a screen is
        alignas(64) float rest[kLanes];
        LANES rest[i] = 1 - src[3][i];
        for (uint32_t c = 0; c < 4; c++) {
            const float* __restrict s = src[c];
            const float* __restrict d = dst[c];
            const float* __restrict a = src[3];
            float* __restrict o = out[c];
            if ((c < 3 ? b.how.srcRgb : b.how.srcAlpha) == 1) LANES o[i] = __builtin_fmaf(s[i], 1.0f, d[i] * rest[i]);
            else LANES o[i] = __builtin_fmaf(s[i], a[i], d[i] * rest[i]);
        }
        return;
    }
    for (uint32_t c = 0; c < 4; c++) {
        const uint32_t op = c < 3 ? rgb : alpha;
        if (op >= 3) {
            if (op == 3) LANES out[c][i] = std::min(src[c][i], dst[c][i]);
            else LANES out[c][i] = std::max(src[c][i], dst[c][i]);
            continue;
        }
        alignas(64) float fs[kLanes], fd[kLanes];
        factor(c < 3 ? b.how.srcRgb : b.how.srcAlpha, c, k, src, dst, second, fs);
        factor(c < 3 ? b.how.dstRgb : b.how.dstAlpha, c, k, src, dst, second, fd);
        if (op == 0) LANES out[c][i] = __builtin_fmaf(src[c][i], fs[i], dst[c][i] * fd[i]);
        else if (op == 1) LANES out[c][i] = src[c][i] * fs[i] - dst[c][i] * fd[i];
        else LANES out[c][i] = dst[c][i] * fd[i] - src[c][i] * fs[i];
    }
}
// COLOR into the texels at T.data + AT of the lanes of MASK
void blendInto(const Target& t, const Blend& b, const float* k, const uint32_t (*color)[kLanes], const uint32_t (*second)[kLanes], const uint64_t* at, uint32_t mask) {
    if (!b.on) {
        encodeTexels(t.format, t.data, at, mask, color, b.channels);
        return;
    }
    alignas(64) uint32_t bits[4][kLanes] = {};
    decodeTexels(t.format, t.data, at, mask, bits);
    alignas(64) float dst[4][kLanes], out[4][kLanes];
    memcpy(dst, bits, sizeof dst);
    blended(b, t.range, k, color, second, dst, out);
    memcpy(bits, out, sizeof bits);
    encodeTexels(t.format, t.data, at, mask, bits, b.channels);
}

// a block of eight by four pixels of four bytes, in the order of the lanes (a quad's two pixels of a row lie side by side)
inline void loadBlock(const uint8_t* at, uint64_t pitch, uint32_t raw[kLanes]) {
    for (uint32_t y = 0; y < kBlockH; y++) {
        for (uint32_t q = 0; q < 4; q++) memcpy(&raw[(y >> 1) * 16 + 4 * q + (y & 1) * 2], at + y * pitch + 8 * q, 8);
    }
}
inline void storeBlock(uint8_t* at, uint64_t pitch, const uint32_t raw[kLanes]) {
    for (uint32_t y = 0; y < kBlockH; y++) {
        for (uint32_t q = 0; q < 4; q++) memcpy(at + y * pitch + 8 * q, &raw[(y >> 1) * 16 + 4 * q + (y & 1) * 2], 8);
    }
}
// blendInto() for 32 texels of RGBA8Unorm or BGRA8Unorm held as words (the same arithmetic, the words' bytes for a gather)
void blendBytes(bool bgra, const Blend& b, const float* k, const uint32_t (*color)[kLanes], const uint32_t (*second)[kLanes], uint32_t raw[kLanes]) {
    alignas(64) float out[4][kLanes];
    const f32* from[4];
    const uint32_t shift[4] = {bgra ? 16u : 0u, 8, bgra ? 0u : 16u, 24};
    for (uint32_t c = 0; c < 4; c++) from[c] = reinterpret_cast<const f32*>(color[c]);
    if (b.on) {
        alignas(64) float dst[4][kLanes];
        for (uint32_t c = 0; c < 4; c++) LANES dst[c][i] = texel::fraction<255>(float(int32_t(raw[i] >> shift[c] & 0xff)));
        blended(b, ColorRange::kUnorm, k, color, second, dst, out);
        for (uint32_t c = 0; c < 4; c++) from[c] = out[c];
    }
    uint32_t keep = 0;
    for (uint32_t c = 0; c < 4; c++) keep |= b.channels >> c & 1 ? 0 : 0xffu << shift[c];
    if (keep == 0) {
        LANES raw[i] = 0;
    } else {
        LANES raw[i] &= keep;
    }
    for (uint32_t c = 0; c < 4; c++) {
        if ((b.channels >> c & 1) == 0) continue;
        const f32* __restrict f = from[c];
        LANES raw[i] |= texel::unorm(f[i], 255.0f) << shift[c];
    }
}

// What one colour does to a pixel of a target, whatever pixel it is: one value (no blend, or one that covers), or for the
// 8-bit formats what each byte becomes. Both are asked of blendInto() itself, so there is no second arithmetic to agree with it.
struct Wash {
    bool made = false, fills = false;
    uint32_t key[4] = {};          // the colour it was made of
    uint8_t value[16] = {};
    uint8_t to[4][256];
};
bool washes(const Target& t, const Blend& b) {
    if (!b.on && b.channels == 0xf) return t.bpp <= 16;
    if (t.bytes == 0) return false;
    // (a byte must not depend on another byte of its pixel)
    auto own = [](uint32_t f) { return f != 8 && f != 9 && f != 10; };
    return !b.on || (own(b.how.srcRgb) && own(b.how.dstRgb));
}
void makeWash(const Target& t, const Blend& b, const float* k, const uint32_t (*color)[kLanes], Wash* w) {
    uint64_t at[kLanes] = {};
    for (uint32_t c = 0; c < 4; c++) w->key[c] = color[c][0];
    w->made = true;
    Target one = t;
    if (!b.on && b.channels == 0xf) {
        one.data = w->value;
        blendInto(one, b, k, color, nullptr, at, 1);
        w->fills = true;
        return;
    }
    uint32_t ramp[256];
    for (uint32_t v = 0; v < 256; v++) ramp[v] = v * 0x01010101u;
    one.data = reinterpret_cast<uint8_t*>(ramp);
    for (uint32_t from = 0; from < 256; from += kLanes) {
        LANES at[i] = 4 * uint64_t(from + i);
        blendInto(one, b, k, color, nullptr, at, ~0u);
    }
    w->fills = true;
    for (uint32_t v = 0; v < 256; v++) {
        for (uint32_t c = 0; c < 4; c++) w->to[c][v] = uint8_t(ramp[v] >> (8 * c));
        w->fills = w->fills && ramp[v] == ramp[0];
    }
    memcpy(w->value, &ramp[0], 4);
}
// COUNT pixels from AT on
void wash(const Wash& w, uint32_t bpp, uint8_t* at, uint32_t count) {
    if (w.fills) {
        if (bpp == 4) {
            uint32_t v;
            memcpy(&v, w.value, 4);
            uint32_t* __restrict p = reinterpret_cast<uint32_t*>(at);
            for (uint32_t i = 0; i < count; i++) p[i] = v;
        } else {
            for (uint32_t i = 0; i < count; i++) memcpy(at + i * bpp, w.value, bpp);
        }
        return;
    }
    uint32_t i = 0;
#if defined(__ARM_NEON)
    if (count >= 16) {
        uint8x16x4_t table[4][4];
        for (uint32_t c = 0; c < 4; c++) {
            for (uint32_t q = 0; q < 4; q++) table[c][q] = vld1q_u8_x4(&w.to[c][64 * q]);
        }
        const uint8x16_t next = vdupq_n_u8(64);
        for (; i + 16 <= count; i += 16) {
            uint8x16x4_t p = vld4q_u8(at + 4 * i);
            for (uint32_t c = 0; c < 4; c++) {
                uint8x16_t x = p.val[c], r = vqtbl4q_u8(table[c][0], x);
                for (uint32_t q = 1; q < 4; q++) x = vsubq_u8(x, next), r = vqtbx4q_u8(r, table[c][q], x);
                p.val[c] = r;
            }
            vst4q_u8(at + 4 * i, p);
        }
    }
#endif
    for (; i < count; i++) {
        uint8_t* p = at + 4 * i;
        for (uint32_t c = 0; c < 4; c++) p[c] = w.to[c][p[c]];
    }
}

// --- a pass's tiles -------------------------------------------------------------------------------------------------------------------------

struct PassJob {
    Target color[kMaxColorOutputs], depth, stencil;
    uint32_t width = 0, height = 0, samples = 1;
    uint32_t clears = 0;            // the attachments cleared as it begins; 8 the depth's bit, 9 the stencil's
    double clearColors[kMaxColorOutputs][4] = {};
    float clearDepth = 1;
    uint8_t clearStencil = 0;
    std::vector<std::unique_ptr<DrawJob>> draws;
    std::vector<Blit> resolves;
    bool stores = false;            // a stage of one of its draws writes memory other than its outputs

    void run();
};

// where in a pixel each sample lies, in sixteenths: the pattern every GPU has for 2 and 4
constexpr int32_t kAt[5][4][2] = {{}, {{8, 8}}, {{12, 12}, {4, 4}}, {}, {{6, 2}, {14, 6}, {2, 10}, {10, 14}}};

struct FragmentRoom {
    Room<uint32_t> slots;
    Room<uint8_t> scratch;
};

inline bool passes(uint32_t function, float a, float b) {
    switch (function) {
    case 0: return false;
    case 1: return a < b;
    case 2: return a == b;
    case 3: return a <= b;
    case 4: return a > b;
    case 5: return a != b;
    case 6: return a >= b;
    default: return true;
    }
}
// the lanes where A compares so with B
uint32_t compare(uint32_t function, const float* a, const float* b) {
    uint32_t m = 0;
    switch (function) {
    case 0: return 0;
    case 1: LANES m |= uint32_t(a[i] < b[i]) << i; return m;
    case 2: LANES m |= uint32_t(a[i] == b[i]) << i; return m;
    case 3: LANES m |= uint32_t(a[i] <= b[i]) << i; return m;
    case 4: LANES m |= uint32_t(a[i] > b[i]) << i; return m;
    case 5: LANES m |= uint32_t(a[i] != b[i]) << i; return m;
    case 6: LANES m |= uint32_t(a[i] >= b[i]) << i; return m;
    default: return ~0u;
    }
}
uint8_t stencilled(uint32_t operation, uint8_t was, uint8_t reference) {
    switch (operation) {
    case 1: return 0;
    case 2: return reference;
    case 3: return was == 255 ? 255 : uint8_t(was + 1);
    case 4: return was == 0 ? 0 : uint8_t(was - 1);
    case 5: return uint8_t(~was);
    case 6: return uint8_t(was + 1);
    case 7: return uint8_t(was - 1);
    default: return was;
    }
}

// the quads of one tile waiting for their fragment stage, and all it works with
class Painter {
public:
    Painter(const PassJob& pass, FragmentRoom& room) : p_(pass), room_(room) {
        memset(systems_, 0, sizeof systems_);
        memset(outputs_, 0, sizeof outputs_);
        memset(targets_, 0, sizeof targets_);
        LANES systems_[kSysLane][i] = i;
    }
    void tile(uint32_t tx, uint32_t ty, const std::pair<const DrawJob*, const Tri*>* list, size_t count) {
        x0_ = int32_t(tx * kTile), y0_ = int32_t(ty * kTile);
        const bool watched = load::byProgram.load(std::memory_order_relaxed);
        if (watched) since_ = nanoseconds(), shaded_ = 0;
        uint32_t under = 0;
        const size_t cover_from = short_ ? covering(list, count, &under) : 0;
        for (size_t i = 0; i < count; i++) {
            if (i < cover_from && list[i].first->onlyColours && (list[i].first->written & ~under) == 0) continue;
            if (list[i].first != d_) {
                flush();
                if (watched) spent();
                take(list[i].first);
            }
            const Tri& t = *list[i].second;
            if (t.square != 0) square(t);
            else if (!(washes_ && washed(t))) cover(t);
        }
        flush();
        if (watched) spent();
    }

private:
    // The first of the last triangles in LIST that paint this tile over, whole and opaque (a screen's picture over the last
    // one's, a window over the wallpaper); UNDER: the colours they do it to. Nobody need draw there what comes before them.
    // 0: none do.
    size_t covering(const std::pair<const DrawJob*, const Tri*>* list, size_t count, uint32_t* under) const {
        if (p_.samples != 1) return 0;
        const int32_t x1 = std::min<int32_t>(x0_ + int32_t(kTile), int32_t(p_.width)) - 1, y1 = std::min<int32_t>(y0_ + int32_t(kTile), int32_t(p_.height)) - 1;
        // the edges of T that do not have the whole tile on their inner side; 8: it does not reach all of it
        auto open = [&](const Tri& t) {
            if (t.square != 0 || t.x0 > x0_ || t.y0 > y0_ || t.x1 <= x1 || t.y1 <= y1) return 8u;
            uint32_t r = 0;
            for (uint32_t k = 0; k < 3; k++) {
                const int64_t e = t.a[k] * (int64_t(x0_) * kSub + kSub / 2) + t.b[k] * (int64_t(y0_) * kSub + kSub / 2) + t.c[k];
                const int64_t across = t.a[k] * int64_t(kSub) * (x1 - x0_), down = t.b[k] * int64_t(kSub) * (y1 - y0_);
                if (e + std::min<int64_t>(0, across) + std::min<int64_t>(0, down) < 0) r |= 1u << k;
            }
            return r;
        };
        for (size_t i = count; i-- > 1;) {
            const DrawJob& d = *list[i].first;
            if (d.hides == 0) continue;
            size_t first = 0;
            const uint32_t mine = open(*list[i].second);
            if (mine == 0) {
                first = i;
            } else if ((mine == 1 || mine == 2 || mine == 4) && list[i - 1].first == &d) {
                // the two halves of a layer: the edge between them is one, and what is not inside it for one is for the other
                const uint32_t other = open(*list[i - 1].second);
                if (other != 1 && other != 2 && other != 4) continue;
                const Tri &s = *list[i].second, &t = *list[i - 1].second;
                const uint32_t j = uint32_t(__builtin_ctz(mine)), k = uint32_t(__builtin_ctz(other));
                if (s.a[j] != -t.a[k] || s.b[j] != -t.b[k] || s.c[j] + t.c[k] < -1) continue;
                first = i - 1;
            }
            if (first == 0) continue;
            // (a stage under them that reads what is there, and has to run, would read what was left out)
            bool all = true, reads = false;
            for (size_t n = 0; n < first; n++) {
                const DrawJob& x = *list[n].first;
                if (x.onlyColours && (x.written & ~d.hides) == 0) continue;
                all = false, reads = reads || x.fetchesTarget;
            }
            if (!all && reads) continue;
            *under = d.hides;
            return first;
        }
        return 0;
    }
    static uint64_t nanoseconds() {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
    }
    void spent() {
        const uint64_t t = nanoseconds();
        if (d_ != nullptr) load::took(d_->name, t - since_, shaded_);
        since_ = t, shaded_ = 0;
    }
    uint64_t since_ = 0, shaded_ = 0;

    void take(const DrawJob* d) {
        d_ = d;
        const ProgramHeader& h = d->fs->header();
        batch_ = Batch{};
        batch_.words = d->fs->words.data();
        batch_.slots = room_.slots.take(size_t(h.slots) * kLanes);
        batch_.scratch = room_.scratch.take(size_t(h.scratchBytes) * kLanes + 64);
        batch_.env = &d->fsEnv;
        batch_.system = systems_;
        batch_.outputs = outputs_;
        batch_.targets = targets_;
        batch_.bary1 = persp_[0], batch_.bary2 = persp_[1];
        batch_.line1 = line_[0], batch_.line2 = line_[1];
        for (uint32_t i = 0; i < 4; i++) batch_.baryDx[i] = dx_[i], batch_.baryDy[i] = dy_[i];
        runPreamble(batch_);

        // whether a triangle of one colour may be laid down as one: nothing is asked of a pixel but that it is covered
        const Draw& a = d->d;
        tests_ = (a.stencil.enabled && p_.stencil.data != nullptr) || (p_.depth.data != nullptr && (a.depth.compare != 7 || a.depth.write));
        washes_ = short_ && d->fs->steady && p_.samples == 1 && d->counter == nullptr && !d->dual && !d->writesDepth && !d->writesMask && !d->toCoverage && d->toOne == 0 && !tests_;
        for (uint32_t k = 0; k < kMaxColorOutputs && washes_; k++) {
            wash_[k].made = false;
            if (writes(k)) washes_ = washes(p_.color[k], d->blend[k]);
        }
        ran_ = false;
    }
    bool writes(uint32_t k) const { return (d_->written >> k & 1) != 0 && p_.color[k].data != nullptr && d_->blend[k].channels != 0; }

    // T of one colour, laid over what it covers of this tile; false, and nothing done, when its colour is not one or it is too small
    bool washed(const Tri& t) {
        const int32_t x0 = std::max(t.x0, x0_), y0 = std::max(t.y0, y0_), x1 = std::min(t.x1, x0_ + int32_t(kTile)), y1 = std::min(t.y1, y0_ + int32_t(kTile));
        if (x0 >= x1 || y0 >= y1) return true;
        if ((x1 - x0) * (y1 - y0) < 256) return false;
        for (uint32_t v : d_->fs->varyings) {
            const uint32_t a = bitsOf(t.at[0][v]);
            // (no number, an infinity and -0 do not come out of the plane's equation as they went in)
            if (a != bitsOf(t.at[1][v]) || a != bitsOf(t.at[2][v]) || a != bitsOf(t.flat[v]) || (a & 0x7f800000u) == 0x7f800000u || a == 0x80000000u) return false;
        }
        flush();
        if (!ran_ || !d_->fs->varyings.empty()) {
            for (uint32_t q = 0; q < kQuads; q++) batch_.quads[q] = VaryingSource{t.at[0], t.at[1], t.at[2], t.flat};
            memset(line_, 0, sizeof line_);
            memset(persp_, 0, sizeof persp_);
            batch_.active = batch_.covered = ~0u;
            batch_.one = true;
            start(batch_);
            while (engine::cpu::run(batch_)) {}
            ran_ = true;
        }
        for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
            if (!writes(k)) continue;
            const uint32_t (*color)[kLanes] = &outputs_[kOutColors + 4 * k];
            Wash& w = wash_[k];
            if (!w.made || w.key[0] != color[0][0] || w.key[1] != color[1][0] || w.key[2] != color[2][0] || w.key[3] != color[3][0]) {
                makeWash(p_.color[k], d_->blend[k], d_->d.blendColor, color, &w);
            }
        }
        auto lay = [&](int32_t x, int32_t y, int32_t width, int32_t height) {
            for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
                if (!writes(k)) continue;
                const Target& c = p_.color[k];
                for (int32_t row = y; row < y + height; row++) wash(wash_[k], c.bpp, c.data + uint64_t(row) * c.pitch + uint64_t(x) * c.bpp, uint32_t(width));
            }
        };
        // a row at a time: what a row of a triangle covers is one run of pixels
        int64_t e[3];
        for (uint32_t k = 0; k < 3; k++) e[k] = t.a[k] * (int64_t(x0) * kSub + kSub / 2) + t.b[k] * (int64_t(y0) * kSub + kSub / 2) + t.c[k];
        const int64_t right = x1 - 1 - x0, down = y1 - 1 - y0;
        bool all = true;
        for (uint32_t k = 0; k < 3; k++) {
            const int64_t ax = t.a[k] * int64_t(kSub) * right, by = t.b[k] * int64_t(kSub) * down;
            all = all && e[k] + std::min<int64_t>(0, ax) + std::min<int64_t>(0, by) >= 0;
        }
        if (all) {
            lay(x0, y0, x1 - x0, y1 - y0);
            return true;
        }
        for (int32_t y = y0; y < y1; y++) {
            int64_t from = 0, to = x1 - x0;   // the pixels with a * x + e >= 0 for all three
            for (uint32_t k = 0; k < 3; k++) {
                const int64_t a = t.a[k] * int64_t(kSub), v = e[k] + t.b[k] * int64_t(kSub) * (y - y0);
                if (a > 0) {
                    if (v < 0) from = std::max(from, (-v + a - 1) / a);
                } else if (a < 0) {
                    to = std::min(to, v < 0 ? 0 : v / -a + 1);
                } else if (v < 0) {
                    to = 0;
                }
            }
            if (from < to) lay(x0 + int32_t(from), y, int32_t(to - from), 1);
        }
        return true;
    }

    // T's pixels in this tile, eight by four at a time
    void cover(const Tri& t) {
        const int32_t x0 = std::max(t.x0, x0_), y0 = std::max(t.y0, y0_), x1 = std::min(t.x1, x0_ + int32_t(kTile)), y1 = std::min(t.y1, y0_ + int32_t(kTile));
        if (x0 >= x1 || y0 >= y1) return;
        int32_t step[3][kLanes];       // what each lane of a block adds to an edge
        int64_t least[3], most[3];
        for (uint32_t e = 0; e < 3; e++) {
            for (uint32_t i = 0; i < kLanes; i++) step[e][i] = t.a[e] * laneX(i) + t.b[e] * laneY(i);
            least[e] = std::min(0, 7 * t.a[e]) + std::min(0, 3 * t.b[e]);
            most[e] = std::max(0, 7 * t.a[e]) + std::max(0, 3 * t.b[e]);
        }
        const uint32_t samples = p_.samples;
        const bool rows = short_ && samples == 1;
        struct Part {
            int32_t x, y;
            uint32_t hit;
        } parts[(kTile / kBlockW) * (kTile / kBlockH)];
        uint32_t held = 0;
        bool began = false;
        // the corners of what is walked all inside the three edges, so is every pixel between them
        bool all = rows;
        for (uint32_t e = 0; e < 3 && all; e++) {
            const int64_t at = t.a[e] * (int64_t(x0 & ~7) * kSub + kSub / 2) + t.b[e] * (int64_t(y0 & ~3) * kSub + kSub / 2) + t.c[e];
            const int64_t across = t.a[e] * int64_t(kSub) * (((x1 + 7) & ~7) - 1 - (x0 & ~7)), down = t.b[e] * int64_t(kSub) * (((y1 + 3) & ~3) - 1 - (y0 & ~3));
            all = at + std::min<int64_t>(0, across) + std::min<int64_t>(0, down) >= 0;
        }
        for (int32_t by = y0 & ~3; by < y1; by += kBlockH) {
            for (int32_t bx = x0 & ~7; bx < x1; bx += kBlockW) {
                uint32_t hit[4], any = 0;
                for (uint32_t s = 0; s < samples; s++) {
                    hit[s] = ~0u;
                    for (uint32_t e = 0; e < 3 && hit[s] != 0 && !all; e++) {
                        const int64_t at = (t.a[e] * (int64_t(bx) * kSub + kAt[samples][s][0] * 16) + t.b[e] * (int64_t(by) * kSub + kAt[samples][s][1] * 16) + t.c[e]) >> 8;
                        if (at + most[e] < 0) {
                            hit[s] = 0;
                        } else if (at + least[e] < 0) {
                            // (the block straddles the edge, so the value here is within the block's own reach: 32 bits hold it)
                            const int32_t from = int32_t(at);
                            uint32_t out = 0;
                            LANES out |= uint32_t(from + step[e][i] < 0) << i;
                            hit[s] &= ~out;
                        }
                    }
                    any |= hit[s];
                }
                if (any == 0) continue;
                if (bx < x0 || by < y0 || bx + int32_t(kBlockW) > x1 || by + int32_t(kBlockH) > y1) {
                    uint32_t in = 0;
                    LANES in |= uint32_t(bx + laneX(i) >= x0 && bx + laneX(i) < x1 && by + laneY(i) >= y0 && by + laneY(i) < y1) << i;
                    any &= in;
                    for (uint32_t s = 0; s < samples; s++) hit[s] &= in;
                    if (any == 0) continue;
                }
                if (!rows) {
                    push(t, bx, by, hit, any);
                } else if (any != ~0u) {
                    parts[held++] = Part{bx, by, any};
                } else {
                    // a block whole: its lanes are rows of pixels. (Two blocks of one triangle share no pixel, so those cut
                    // by an edge may wait for the end; what other triangles left waiting may not)
                    if (!began) flush();
                    began = true;
                    block(t, bx, by);
                }
            }
        }
        for (uint32_t i = 0; i < held; i++) push(t, parts[i].x, parts[i].y, &parts[i].hit, parts[i].hit);
    }
    void block(const Tri& t, int32_t bx, int32_t by) {
        for (uint32_t q = 0; q < kQuads; q++) qx_[q] = bx + int32_t(q & 3) * 2, qy_[q] = by + int32_t(q >> 2) * 2, tri_[q] = &t;
        quads_ = kQuads;
        cover_[0] = ~0u;
        whole_ = true;
        flush();
        whole_ = false;
    }
    void square(const Tri& t) {
        const int32_t x0 = std::max(t.x0, x0_), y0 = std::max(t.y0, y0_), x1 = std::min(t.x1, x0_ + int32_t(kTile)), y1 = std::min(t.y1, y0_ + int32_t(kTile));
        for (int32_t by = y0 & ~3; by < y1; by += kBlockH) {
            for (int32_t bx = x0 & ~7; bx < x1; bx += kBlockW) {
                uint32_t hit[4] = {}, any = 0;
                for (uint32_t s = 0; s < p_.samples; s++) {
                    LANES {
                        const int32_t px = bx + laneX(i), py = by + laneY(i);
                        const float fx = float(px) + float(kAt[p_.samples][s][0]) / 16.0f - t.ox, fy = float(py) + float(kAt[p_.samples][s][1]) / 16.0f - t.oy;
                        hit[s] |= uint32_t(px >= x0 && px < x1 && py >= y0 && py < y1 && fx >= 0 && fx < t.square && fy >= 0 && fy < t.square) << i;
                    }
                    any |= hit[s];
                }
                if (any != 0) push(t, bx, by, hit, any);
            }
        }
    }
    static int32_t laneX(uint32_t i) { return int32_t((i >> 2 & 3) * 2 + (i & 1)); }
    static int32_t laneY(uint32_t i) { return int32_t((i >> 4) * 2 + (i >> 1 & 1)); }

    void push(const Tri& t, int32_t bx, int32_t by, const uint32_t* hit, uint32_t any) {
        for (uint32_t q = 0; q < kQuads; q++) {
            if ((any >> (4 * q) & 15) == 0) continue;
            const int32_t x = bx + int32_t(q & 3) * 2, y = by + int32_t(q >> 2) * 2;
            // (the same pixels again: what is waiting goes first, or the blend would take both against the old value)
            for (uint32_t k = 0; k < quads_; k++) {
                if (qx_[k] == x && qy_[k] == y) {
                    flush();
                    break;
                }
            }
            qx_[quads_] = x, qy_[quads_] = y, tri_[quads_] = &t;
            for (uint32_t s = 0; s < p_.samples; s++) cover_[s] |= (hit[s] >> (4 * q) & 15) << (4 * quads_);
            if (++quads_ == kQuads) flush();
        }
    }

    // the planes at every lane, at the place (SX, SY) of its pixel
    void planes(float sx, float sy, float* __restrict l1, float* __restrict l2) const {
        if (whole_) {
            alignas(64) static constexpr int32_t kX[kLanes] = {0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7};
            alignas(64) static constexpr int32_t kY[kLanes] = {0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3};
            const Tri& t = *tri_[0];
            const int32_t bx = qx_[0], by = qy_[0];
            const float ox = t.ox, oy = t.oy, l1x = t.l1x, l1y = t.l1y, l2x = t.l2x, l2y = t.l2y;
            LANES {
                const float x = float(bx + kX[i]) + sx - ox, y = float(by + kY[i]) + sy - oy;
                l1[i] = __builtin_fmaf(l1x, x, l1y * y);
                l2[i] = __builtin_fmaf(l2x, x, l2y * y);
            }
            return;
        }
        for (uint32_t q = 0; q < quads_; q++) {
            const Tri& t = *tri_[q];
            for (uint32_t k = 0; k < 4; k++) {
                const float x = float(qx_[q] + int32_t(k & 1)) + sx - t.ox, y = float(qy_[q] + int32_t(k >> 1)) + sy - t.oy;
                // (how it is rounded is written out, here and above: a compiler left to choose does not choose the same twice)
                l1[4 * q + k] = __builtin_fmaf(t.l1x, x, t.l1y * y);
                l2[4 * q + k] = __builtin_fmaf(t.l2x, x, t.l2y * y);
            }
        }
    }
    void depthsAt(float sx, float sy, float* z) const {
        float l1[kLanes], l2[kLanes];
        planes(sx, sy, l1, l2);
        const Viewport& v = d_->d.viewport;
        const float lo = float(std::min(v.znear, v.zfar)), hi = float(std::max(v.znear, v.zfar));
        for (uint32_t q = 0; q < quads_; q++) {
            const Tri& t = *tri_[q];
            for (uint32_t i = 4 * q; i < 4 * q + 4; i++) z[i] = std::min(std::max(t.z[0] + (t.z[1] - t.z[0]) * l1[i] + (t.z[2] - t.z[0]) * l2[i], lo), hi);
        }
    }

    uint64_t offsetOf(const Target& t, uint32_t lane, uint32_t s) const {
        const uint32_t q = lane >> 2;
        return uint64_t(qy_[q] + int32_t(lane >> 1 & 1)) * t.pitch + (uint64_t(qx_[q] + int32_t(lane & 1)) * p_.samples + s) * t.bpp;
    }

    // the depth and the stencil test of sample S at the lanes of MASK: those that pass, and what is written meanwhile
    uint32_t test(uint32_t s, uint32_t mask, const float* z) const {
        const Draw& d = d_->d;
        const bool stencil = d.stencil.enabled && p_.stencil.data != nullptr;
        const bool depth = p_.depth.data != nullptr && (d.depth.compare != 7 || d.depth.write);
        if (!stencil && !depth) return mask;
        uint32_t pass = mask;
        alignas(64) float was[kLanes] = {};
        if (depth) {
            for (uint32_t m = mask; m != 0; m &= m - 1) {
                const uint32_t i = uint32_t(__builtin_ctz(m));
                memcpy(&was[i], p_.depth.data + offsetOf(p_.depth, i, s), 4);
            }
            pass &= compare(d.depth.compare, z, was);
        }
        if (stencil) {
            uint32_t through = 0;
            for (uint32_t m = mask; m != 0; m &= m - 1) {
                const uint32_t i = uint32_t(__builtin_ctz(m));
                const bool front = tri_[i >> 2]->front;
                const StencilFace& f = front ? d.stencil.front : d.stencil.back;
                const uint8_t reference = uint8_t(front ? d.stencil.frontReference : d.stencil.backReference);
                uint8_t* at = p_.stencil.data + offsetOf(p_.stencil, i, s);
                const uint8_t old = *at;
                const bool ok = passes(f.compare, float(reference & f.readMask & 0xff), float(old & f.readMask & 0xff));
                const uint32_t operation = !ok ? f.stencilFail : (pass >> i & 1) == 0 ? f.depthFail : f.pass;
                const uint8_t made = stencilled(operation, old, reference), writes = uint8_t(f.writeMask);
                if (operation != 0) *at = uint8_t((old & ~writes) | (made & writes));
                through |= uint32_t(ok) << i;
            }
            pass &= through;
        }
        if (depth && d.depth.write) {
            for (uint32_t m = pass; m != 0; m &= m - 1) {
                const uint32_t i = uint32_t(__builtin_ctz(m));
                memcpy(p_.depth.data + offsetOf(p_.depth, i, s), &z[i], 4);
            }
        }
        return pass;
    }

    void flush() {
        if (quads_ == 0) return;
        const DrawJob& d = *d_;
        uint32_t cover[4];
        memcpy(cover, cover_, sizeof cover);
        if (d.early) {
            alignas(64) float z[kLanes] = {};
            for (uint32_t s = 0; s < p_.samples; s++) {
                if (cover[s] == 0 || !tests_) continue;
                depthsAt(float(kAt[p_.samples][s][0]) / 16.0f, float(kAt[p_.samples][s][1]) / 16.0f, z);
                cover[s] = test(s, cover[s], z);
            }
            count(cover);
        }
        if (!d.perSample) {
            shade(cover, 0, p_.samples);
        } else {
            for (uint32_t s = 0; s < p_.samples; s++) {
                uint32_t one[4] = {};
                one[s] = cover[s];
                shade(one, s, s + 1);
            }
        }
        quads_ = 0;
        memset(cover_, 0, sizeof cover_);
    }
    void count(const uint32_t* cover) const {
        if (d_->counter == nullptr) return;
        uint64_t seen = 0;
        for (uint32_t s = 0; s < p_.samples; s++) seen += uint32_t(__builtin_popcount(cover[s]));
        if (seen != 0) __atomic_fetch_add(reinterpret_cast<uint64_t*>(d_->counter), seen, __ATOMIC_RELAXED);
    }

    // the fragment stage once over the waiting quads, for samples FROM to TO, and what it leaves written
    void shade(uint32_t cover[4], uint32_t from, uint32_t to) {
        const DrawJob& d = *d_;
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
        planes(px, py, line_[0], line_[1]);
        batch_.one = whole_;
        // (nothing to correct for, and nobody who asks for 1 / w)
        const bool level = whole_ && tri_[0]->level && !d.fs->moves && !d.fs->reads(kSysFragW);
        if (level) {
            memcpy(persp_, line_, sizeof persp_);
            for (uint32_t q = 0; q < kQuads; q++) batch_.quads[q] = VaryingSource{tri_[0]->at[0], tri_[0]->at[1], tri_[0]->at[2], tri_[0]->flat};
        }
        for (uint32_t q = 0; q < quads_ && !level; q++) {
            const Tri& t = *tri_[q];
            batch_.quads[q] = VaryingSource{t.at[0], t.at[1], t.at[2], t.flat};
            const float w1 = t.w[1] - t.w[0], w2 = t.w[2] - t.w[0];
            for (uint32_t i = 4 * q; i < 4 * q + 4; i++) {
                const float w = t.w[0] + w1 * line_[0][i] + w2 * line_[1][i];
                w_[i] = w;
                persp_[0][i] = t.level ? line_[0][i] : line_[0][i] * t.w[1] / w;
                persp_[1][i] = t.level ? line_[1][i] : line_[1][i] * t.w[2] / w;
            }
            if (d.fs->moves) {
                const float wx = w1 * t.l1x + w2 * t.l2x, wy = w1 * t.l1y + w2 * t.l2y;
                for (uint32_t i = 4 * q; i < 4 * q + 4; i++) {
                    dx_[2][i] = t.l1x, dx_[3][i] = t.l2x, dy_[2][i] = t.l1y, dy_[3][i] = t.l2y;
                    dx_[0][i] = t.level ? t.l1x : (t.l1x * t.w[1] - persp_[0][i] * wx) / w_[i];
                    dx_[1][i] = t.level ? t.l2x : (t.l2x * t.w[2] - persp_[1][i] * wx) / w_[i];
                    dy_[0][i] = t.level ? t.l1y : (t.l1y * t.w[1] - persp_[0][i] * wy) / w_[i];
                    dy_[1][i] = t.level ? t.l2y : (t.l2y * t.w[2] - persp_[1][i] * wy) / w_[i];
                }
            }
        }
        if (d.fs->systems != 0) systems(px, py, cover, from, to, any);
        if (d.fetchesTarget) {
            for (uint32_t k = 0; k < kMaxColorOutputs; k++) {
                if (p_.color[k].data == nullptr) continue;
                if (whole_ && p_.color[k].format == PixelFormat::kRGBA16Float) {
                    loadHalves(p_.color[k].data + uint64_t(qy_[0]) * p_.color[k].pitch + uint64_t(qx_[0]) * 8, p_.color[k].pitch, &targets_[4 * k]);
                    continue;
                }
                uint64_t at[kLanes] = {};
                for (uint32_t i = 0; i < 4 * quads_; i++) at[i] = offsetOf(p_.color[k], i, from);
                decodeTexels(p_.color[k].format, p_.color[k].data, at, inside(active), &targets_[4 * k]);
            }
        }
        batch_.active = active;
        batch_.covered = any;
        start(batch_);
        while (engine::cpu::run(batch_)) {}
        const uint32_t live = ~batch_.killed;
        for (uint32_t s = from; s < to; s++) {
            cover[s] &= live;
            if (d.writesMask) {
                uint32_t keep = 0;
                LANES keep |= (outputs_[kOutSampleMask][i] >> s & 1) << i;
                cover[s] &= keep;
            }
            if (d.toCoverage) {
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
        if (!d.early) {
            alignas(64) float z[kLanes] = {};
            for (uint32_t s = from; s < to; s++) {
                if (cover[s] == 0 || !tests_) continue;
                if (d.writesDepth) {
                    const Viewport& v = d.d.viewport;
                    const float lo = float(std::min(v.znear, v.zfar)), hi = float(std::max(v.znear, v.zfar));
                    const f32* o = reinterpret_cast<const f32*>(outputs_[kOutDepth]);
                    LANES z[i] = std::min(std::max(o[i], lo), hi);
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
            if ((d.written >> k & 1) == 0 || p_.color[k].data == nullptr || d.blend[k].channels == 0) continue;
            for (uint32_t s = from; s < to; s++) {
                if (cover[s] != 0) write(p_.color[k], d.blend[k], &outputs_[kOutColors + 4 * k], cover[s], s);
            }
        }
    }
    // of the lanes of MASK, those whose pixel the window has: a quad at the edge of an odd window has helpers outside it
    uint32_t inside(uint32_t mask) const {
        uint32_t in = 0;
        for (uint32_t i = 0; i < 4 * quads_; i++) {
            in |= uint32_t(qx_[i >> 2] + int32_t(i & 1) < int32_t(p_.width) && qy_[i >> 2] + int32_t(i >> 1 & 1) < int32_t(p_.height)) << i;
        }
        return mask & in;
    }
    void systems(float px, float py, const uint32_t* cover, uint32_t from, uint32_t to, uint32_t any) {
        const Code& c = *d_->fs;
        auto floats = [&](System s) { return reinterpret_cast<f32*>(systems_[s]); };
        const uint32_t count = 4 * quads_;
        if (c.reads(kSysFragX)) for (uint32_t i = 0; i < count; i++) floats(kSysFragX)[i] = float(qx_[i >> 2] + int32_t(i & 1)) + px;
        if (c.reads(kSysFragY)) for (uint32_t i = 0; i < count; i++) floats(kSysFragY)[i] = float(qy_[i >> 2] + int32_t(i >> 1 & 1)) + py;
        if (c.reads(kSysFragZ)) depthsAt(px, py, reinterpret_cast<float*>(systems_[kSysFragZ]));
        if (c.reads(kSysFragW)) memcpy(systems_[kSysFragW], w_, sizeof w_);
        if (c.reads(kSysFrontFace)) for (uint32_t i = 0; i < count; i++) systems_[kSysFrontFace][i] = tri_[i >> 2]->front ? ~0u : 0;
        if (c.reads(kSysPrimitiveId)) for (uint32_t i = 0; i < count; i++) systems_[kSysPrimitiveId][i] = tri_[i >> 2]->primitive;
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
                const Tri& t = *tri_[i >> 2];
                const float side = t.square != 0 ? t.square : 1.0f;
                floats(kSysPointX)[i] = t.square == 0 ? 0 : (float(qx_[i >> 2] + int32_t(i & 1)) + px - t.ox) / side;
                floats(kSysPointY)[i] = t.square == 0 ? 0 : (float(qy_[i >> 2] + int32_t(i >> 1 & 1)) + py - t.oy) / side;
            }
        }
        if (c.reads(kSysBaryX)) for (uint32_t i = 0; i < count; i++) floats(kSysBaryX)[i] = 1 - persp_[0][i] - persp_[1][i];
        if (c.reads(kSysBaryY)) memcpy(systems_[kSysBaryY], persp_[0], sizeof persp_[0]);
        if (c.reads(kSysBaryZ)) memcpy(systems_[kSysBaryZ], persp_[1], sizeof persp_[1]);
    }

    void write(const Target& t, const Blend& b, const uint32_t (*color)[kLanes], uint32_t mask, uint32_t s) {
        const uint32_t (*second)[kLanes] = d_->dual ? &outputs_[kOutDualSource] : nullptr;
        if (whole_ && mask == ~0u && t.format == PixelFormat::kR32Float && !b.on) {
            uint8_t* at = t.data + uint64_t(qy_[0]) * t.pitch + uint64_t(qx_[0]) * 4;
            if (b.channels & 1) storeBlock(at, t.pitch, color[0]);
            return;
        }
        if (whole_ && mask == ~0u && t.format == PixelFormat::kRGBA16Float) {
            uint8_t* at = t.data + uint64_t(qy_[0]) * t.pitch + uint64_t(qx_[0]) * 8;
            if (!b.on && b.channels == 0xf) return storeHalves(at, t.pitch, color);
            alignas(64) uint32_t there[4][kLanes];
            loadHalves(at, t.pitch, there);
            if (b.on) {
                alignas(64) float dst[4][kLanes], out[4][kLanes];
                memcpy(dst, there, sizeof dst);
                blended(b, t.range, d_->d.blendColor, color, second, dst, out);
                for (uint32_t c = 0; c < 4; c++) {
                    if (b.channels >> c & 1) memcpy(there[c], out[c], sizeof there[c]);
                }
            } else {
                for (uint32_t c = 0; c < 4; c++) {
                    if (b.channels >> c & 1) memcpy(there[c], color[c], sizeof there[c]);
                }
            }
            return storeHalves(at, t.pitch, there);
        }
        if (whole_ && mask == ~0u && (t.bytes == 1 || t.bytes == 2)) {
            uint8_t* at = t.data + uint64_t(qy_[0]) * t.pitch + uint64_t(qx_[0]) * 4;
            alignas(64) uint32_t raw[kLanes];
            if (b.on || b.channels != 0xf) loadBlock(at, t.pitch, raw);
            blendBytes(t.bytes == 2, b, d_->d.blendColor, color, second, raw);
            storeBlock(at, t.pitch, raw);
            return;
        }
        uint64_t at[kLanes] = {};
        for (uint32_t i = 0; i < 4 * quads_; i++) at[i] = offsetOf(t, i, s);
        blendInto(t, b, d_->d.blendColor, color, second, at, mask);
    }

    const PassJob& p_;
    FragmentRoom& room_;
    const DrawJob* d_ = nullptr;
    int32_t x0_ = 0, y0_ = 0;
    uint32_t quads_ = 0;
    const bool short_ = shortWays();
    bool whole_ = false;           // what waits is one block of one triangle, every pixel of it covered
    bool tests_ = false;           // the draw has a depth or a stencil test, or writes the depth
    bool washes_ = false, ran_ = false;
    Wash wash_[kMaxColorOutputs];
    int32_t qx_[kQuads] = {}, qy_[kQuads] = {};
    const Tri* tri_[kQuads] = {};
    uint32_t cover_[4] = {};
    Batch batch_;
    alignas(64) uint32_t systems_[kSystemCount][kLanes];
    alignas(64) uint32_t outputs_[kMaxFragmentOutputs][kLanes];
    alignas(64) uint32_t targets_[4 * kMaxColorOutputs][kLanes];
    alignas(64) float line_[2][kLanes] = {}, persp_[2][kLanes] = {}, w_[kLanes] = {}, dx_[4][kLanes] = {}, dy_[4][kLanes] = {};
};

void PassJob::run() {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if ((clears >> i & 1) && color[i].data != nullptr) clearColor(color[i], samples, clearColors[i]);
    }
    if ((clears >> 8 & 1) && depth.data != nullptr) {
        fillRect(depth.data, depth.pitch, depth.width * samples, depth.height, reinterpret_cast<const uint8_t*>(&clearDepth), 4);
    }
    if ((clears >> 9 & 1) && stencil.data != nullptr) fillRect(stencil.data, stencil.pitch, stencil.width * samples, stencil.height, &clearStencil, 1);

    const uint32_t across = (width + kTile - 1) / kTile, down = (height + kTile - 1) / kTile;
    std::vector<std::vector<std::pair<const DrawJob*, const Tri*>>> bins(size_t(across) * down);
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
            static thread_local FragmentRoom room;
            Painter painter(*this, room);
            const auto& bin = bins[used[i]];
            painter.tile(used[i] % across, used[i] / across, bin.data(), bin.size());
        });
        for (auto& b : bins) b.clear();
        for (size_t i = first; i < end; i++) {
            DrawJob& d = *draws[i];
            d.pieces = {}, d.position = {}, d.distances = {}, d.sizes = {}, d.varyings = {}, d.primitives = {};
        }
        first = end;
        waiting = 0;
    };
    for (size_t i = 0; i < draws.size(); i++) {
        DrawJob& d = *draws[i];
        d.serial = ++serials;
        if (d.counter != nullptr && d.d.visibilityReset) memset(d.counter, 0, 8);
        if (!d.geometry()) continue;
        for (const Piece& piece : d.pieces) {
            for (const Tri& t : piece.tris) {
                for (uint32_t ty = uint32_t(t.y0) / kTile; ty <= uint32_t(t.y1 - 1) / kTile; ty++) {
                    for (uint32_t tx = uint32_t(t.x0) / kTile; tx <= uint32_t(t.x1 - 1) / kTile; tx++) bins[size_t(ty) * across + tx].emplace_back(&d, &t);
                }
            }
            waiting += piece.tris.size();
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
    const FormatInfo &sf = src.info(), &df = dst.info();
    if (sf.twoPlane || df.twoPlane) return refuse(why, std::string("a copy of a ") + (sf.twoPlane ? sf.name : df.name) + " texture: it is two planes of different sizes");
    // (one memory layout: an sRGB format and its plain one are)
    if (sf.bytesPerPixel != df.bytesPerPixel || sf.swap != df.swap || sf.fmt6 != df.fmt6 || sf.depth != df.depth) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    if (s.slice >= src.slices() || d.slice >= dst.slices()) {
        return refuse(why, "a copy from slice " + n(s.slice) + " of " + n(src.slices()) + " into slice " + n(d.slice) + " of " + n(dst.slices()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const render::BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") into " + n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) +
                               "): a rectangle outside its level or empty");
    }
    if (rotation > 5) return refuse(why, "a copy turned by rotation " + n(rotation) + ": there are 0 to 5");
    const bool quarter = rotation == 1 || rotation == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (rotation != 0 && (scaled || linear || src.samples() != 1)) return refuse(why, "a turned copy that scales, filters or resolves: it is copied pixel for pixel or not at all");
    if (dst.samples() != 1) return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    if (src.samples() != 1 && scaled) return refuse(why, "a resolve that scales: a multisample source is resolved pixel for pixel");
    if (linear && scaled && sf.element != kElemFloat) return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    if ((scaled || rotation != 0) && (sf.blockW > 1 || sf.blockH > 1)) return refuse(why, std::string("a scaled or turned copy of ") + sf.name + ": its blocks are copied whole");
    if (((linear && scaled) || src.samples() != 1) && !formatServed(src.format())) return refuse(why, std::string("a filtered copy of ") + sf.name + ": the processor has no decoder for it");
    if (src.contents() == nullptr || dst.contents() == nullptr) return refuse(why, "a copy of a texture whose memory is mapped nowhere in this process");
    out->src = targetOf(src, srcLevel, s.slice);
    out->dst = targetOf(dst, dstLevel, d.slice);
    out->s = s, out->d = d;
    out->samples = src.samples();
    out->average = sf.element == kElemFloat && !sf.depth;
    out->rotation = rotation;
    out->linear = linear;
    out->blockW = sf.blockW, out->blockH = sf.blockH;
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
            const render::BlitRect all{0, 0, p->color[i].width, p->color[i].height};
            if (!blitOf(*a.texture, a.level, all, *a.resolve, a.resolveLevel, all, false, 0, &b, why)) return false;
            b.src = p->color[i];   // (the slice drawn into)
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
void Recorder::copyRows(const Buffer& from, const Buffer& to, std::vector<render::Rows> rows) {
    endPass();
    const uint8_t* a = static_cast<const uint8_t*>(from.contents());
    uint8_t* b = static_cast<uint8_t*>(to.contents());
    for (render::Rows& r : rows) r.from -= from.gpuAddress(), r.to -= to.gpuAddress();
    s_->jobs.push_back([a, b, rows = std::move(rows)] {
        for (const render::Rows& r : rows) {
            const uint64_t row = r.width * r.bytes;
            runRows(r.height, row, [&](uint32_t y) { memmove(b + r.to + y * r.toPitch, a + r.from + y * r.fromPitch, row); });
        }
    });
}
void Recorder::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    endPass();
    uint8_t* at = static_cast<uint8_t*>(b.contents()) + offset;
    s_->jobs.push_back([at, length, value] { memset(at, value, length); });
}

bool Recorder::dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& b, std::string* why) {
    const std::string name = nameOf(k);
    uint64_t threads = 1;
    for (uint32_t i = 0; i < 3; i++) {
        if (args == nullptr && groups[i] == 0) return refuse(why, std::string("a grid of 0 work groups along ") + "xyz"[i]);
        if (local[i] == 0 || local[i] > compute::kMaxLocalThreads) {
            return refuse(why, "a threadgroup of " + n(local[i]) + " along " + "xyz"[i] + ": 1 to " + n(compute::kMaxLocalThreads));
        }
        if (!k.localSizeVariable && local[i] != k.localSize[i]) return refuse(why, name + " fixes its threadgroup size, and the dispatch asks for another");
        threads *= local[i];
    }
    if (threads > compute::kMaxLocalThreads) return refuse(why, "a threadgroup of " + n(threads) + " threads: " + n(compute::kMaxLocalThreads) + " is the most");
    const uint32_t shared = std::max(k.sharedSize, b.sharedBytes);
    if (shared > compute::kMaxSharedBytes) return refuse(why, name + " with " + n(shared) + " bytes of threadgroup memory: " + n(compute::kMaxSharedBytes) + " is the most");
    auto d = std::make_shared<Dispatch>();
    if ((d->code = s_->codeOf(k, kRunsAsKernel, why)) == nullptr) return false;
    // what the caller binds, held as a GPU's descriptors are: a device buffer left out is refused where the kernel names it
    for (uint32_t i = 0; i < k.numSsbos && i < 32; i++) {
        if ((i >= b.buffers.size() || b.buffers[i].buffer == nullptr) && (k.ssboUndeclared >> i & 1) == 0) return refuse(why, name + ": no buffer bound at index " + n(i));
    }
    if (!bindBuffers(k, b, &d->env, why) || !bindTextures(k, b, false, &d->env, why)) return false;
    if (b.threadgroupBasesUbo != 0 && b.threadgroupBasesUbo <= 32) {
        d->basesUbo = b.threadgroupBasesUbo;
        if (b.threadgroupBases.size() > std::size(d->env.threadgroupBases)) return refuse(why, name + ": " + n(b.threadgroupBases.size()) + " words of threadgroup bases");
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
    if (d.depth.compare > 7) return refuse(why, "depth compare function " + n(d.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    if (d.stencil.enabled && pass.stencil == nullptr) return refuse(why, "a stencil test with no stencil attachment");
    for (const StencilFace* f : {&d.stencil.front, &d.stencil.back}) {
        if (d.stencil.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face outside MTLCompareFunction and MTLStencilOperation, which run 0 to 7");
        }
    }
    if (uint32_t(d.primitive) > 4) return refuse(why, "primitive " + n(uint32_t(d.primitive)) + ": MTLPrimitiveType runs Point 0 to TriangleStrip 4");
    if (!std::isfinite(d.bias.constant) || !std::isfinite(d.bias.slope) || !std::isfinite(d.bias.clamp)) return refuse(why, "a depth bias that is not a finite number");
    if (d.cullMode > 2 || d.winding > 1) return refuse(why, "cull mode " + n(d.cullMode) + ", winding " + n(d.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    if (d.indirect != nullptr) {
        const uint64_t bytes = d.indexBuffer != nullptr ? 20 : 16;
        if (d.indirectOffset % 4 != 0 || d.indirectOffset > d.indirect->length() || bytes > d.indirect->length() - d.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(d.indirectOffset) + " of a " + n(d.indirect->length()) + "-byte buffer: inside it, at a multiple of 4");
        }
        j->arguments = BufferView{static_cast<uint8_t*>(d.indirect->contents()) + d.indirectOffset, bytes};
    } else if (d.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (d.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (d.indexBuffer != nullptr) {
        if (d.indexType > 1) return refuse(why, "index type " + n(d.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        const uint32_t size = d.indexType == 0 ? 2 : 4;
        if (d.indexOffset % size != 0 || d.indexOffset > d.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(d.indexOffset) + ": a multiple of the index size (" + n(size) + ") inside the buffer");
        }
        j->indices = BufferView{static_cast<uint8_t*>(d.indexBuffer->contents()) + d.indexOffset, d.indexBuffer->length() - d.indexOffset};
        if (d.indirect == nullptr && d.vertexCount > j->indices.bytes / size) {
            return refuse(why, "a draw of " + n(d.vertexCount) + " indices from an index buffer holding " + n(j->indices.bytes / size) + " past its offset");
        }
    }
    if (d.visibilityMode > 2) return refuse(why, "visibility result mode " + n(d.visibilityMode) + ": MTLVisibilityResultMode is 0 to 2");
    if (d.visibilityMode != 0) {
        if (d.visibility == nullptr) return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        if (d.visibilityOffset % 8 != 0 || d.visibilityOffset > d.visibility->length() || 8 > d.visibility->length() - d.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(d.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the buffer");
        }
        j->counter = static_cast<uint8_t*>(d.visibility->contents()) + d.visibilityOffset;
    }
    // --- the pass: the open one when it draws into the same memory and nothing is to be cleared ---
    std::shared_ptr<PassJob> p;
    State::Place at[kMaxColorOutputs + 2];
    if (!s_->begin(pass, &p, at, why)) return false;
    const bool joins = s_->open != nullptr && p->clears == 0 && std::equal(at, at + kMaxColorOutputs + 2, s_->places);
    if (program.samples != p->samples) {
        return refuse(why, "a pipeline of " + n(program.samples) + " sample(s) a pixel in a pass of " + n(p->samples));
    }
    // --- the window ---
    const Viewport& vp = d.viewport;
    if (!std::isfinite(vp.x) || !std::isfinite(vp.y) || !std::isfinite(vp.width) || !std::isfinite(vp.height) || !std::isfinite(vp.znear) || !std::isfinite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    const double W = p->width, H = p->height;
    if (!(vp.width > 0) || !(vp.height > 0)) return refuse(why, "a viewport with a side that is not positive");
    if (vp.x >= W || vp.y >= H || vp.x + vp.width <= 0 || vp.y + vp.height <= 0) return refuse(why, "a viewport that covers no pixel of the target");
    const Scissor whole{0, 0, p->width, p->height};
    const Scissor& sc = d.scissor.width == 0 ? whole : d.scissor;
    if (sc.height == 0 || uint64_t(sc.x) + sc.width > p->width || uint64_t(sc.y) + sc.height > p->height) {
        return refuse(why, "a scissor of " + n(sc.width) + " x " + n(sc.height) + " at (" + n(sc.x) + ", " + n(sc.y) + ") in a target of " + n(p->width) + " x " + n(p->height));
    }
    j->sx0 = std::max(sc.x, uint32_t(std::max(0.0, std::floor(vp.x)))), j->sy0 = std::max(sc.y, uint32_t(std::max(0.0, std::floor(vp.y))));
    j->sx1 = std::min(sc.x + sc.width, uint32_t(std::min(W, std::ceil(vp.x + vp.width)))), j->sy1 = std::min(sc.y + sc.height, uint32_t(std::min(H, std::ceil(vp.y + vp.height))));
    // --- what the stages read ---
    if (!render::checkAttributes(vs, program.vertexDescriptor, d, vsb, why)) return false;
    for (uint32_t i = 0; i < vs.numInputs; i++) {
        constexpr uint32_t kGeneric0 = 15;   // VERT_ATTRIB_GENERIC0
        if (vs.inputs[i].sysval || vs.inputs[i].slot < kGeneric0) continue;
        Fetch f{};
        f.location = vs.inputs[i].slot - kGeneric0;
        const VertexAttribute& a = program.vertexDescriptor.attributes[f.location];
        const VertexLayout& l = program.vertexDescriptor.layouts[a.bufferIndex];
        if (!describe(a.format, &f)) return refuse(why, "[[attribute(" + n(f.location) + ")]] is MTLVertexFormat " + n(uint32_t(a.format)) + ", which the processor does not read");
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
        if (b.writeMask > 0xf) return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
        if (b.enabled && p->color[i].range == ColorRange::kInteger) return refuse(why, "blending into an integer format, which has no blend (Metal refuses the pipeline too)");
        if (b.enabled && (b.srcRgb > 18 || b.dstRgb > 18 || b.srcAlpha > 18 || b.dstAlpha > 18 || b.rgbOp > 4 || b.alphaOp > 4)) {
            return refuse(why, "a blend factor past 18 or an operation past 4");
        }
        Blend& o = j->blend[i];
        o.channels = 0;
        for (uint32_t c = 0; c < 4; c++) o.channels |= (b.writeMask & (8u >> c)) != 0 ? 1u << c : 0;
        o.on = b.enabled, o.how = b;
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
            if ((j->written >> i & 1) && !j->blend[i].on && j->blend[i].channels == 0xf) j->hides |= 1u << i;
        }
    }
    if (j->name != nullptr) {
        // what decides how fast its pixels are: the colours it writes and the first texture it reads
        std::string more = std::string(j->name) + " [to";
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (j->written >> i & 1) more += " " + n(uint32_t(p->color[i].format)) + (j->blend[i].on ? "b" : "") + (j->blend[i].channels != 0xf ? "m" + n(j->blend[i].channels) : "");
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

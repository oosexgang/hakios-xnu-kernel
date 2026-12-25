// The processor's shader core: a program's instructions over 32 lanes at a time (cpu.hpp).
//
// SPDX-License-Identifier: MIT
#include <cmath>
#include <cstdio>
#include <cstring>

#include "cpu/cpu.hpp"
#include "core/half.hpp"

namespace arcturus::engine::cpu {

namespace {

constexpr const char* kNames[] = {
#define X(name, sig) #name,
    ARCTURUS_CPU_OPS(X)
#undef X
};
constexpr const char* kSignatures[] = {
#define X(name, sig) sig,
    ARCTURUS_CPU_OPS(X)
#undef X
};
constexpr uint32_t lengthOf(const char* s) { return *s == 0 ? 0 : 1 + lengthOf(s + 1); }
constexpr uint32_t kLengths[] = {
#define X(name, sig) 1 + lengthOf(sig),
    ARCTURUS_CPU_OPS(X)
#undef X
};
static_assert(lengthOf("eeeeiiioooooooooooooooo") == 4 + 3 + 16, "kTex: x y z, layer, lod, reference, ddx, ddy, offset, sample");

// the lanes as floats: the same words, read the other way
typedef float __attribute__((may_alias)) f32;
typedef int32_t __attribute__((may_alias)) i32;

constexpr uint32_t kAll = ~0u;
constexpr uint32_t kMaxTurns = 1u << 24;   // a loop past this is one that never ends: a GPU would be reset

// (what is multiplied and added in one step is written out as such: rust/src/exec.rs is to answer the same bits)
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif
inline float fused(float a, float b, float c) { return __builtin_fmaf(a, b, c); }

#define LANES for (uint32_t i = 0; i < kLanes; i++)

inline uint32_t bitsOf(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
inline float floatOf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

// log2 of a positive normal float: the exponent, and 2 atanh of the mantissa about 1 (within 2 units of the last place)
inline float log2Of(float x) {
    // a subnormal is scaled up first
    const bool tiny = x < 1.17549435e-38f;
    const uint32_t u = bitsOf(tiny ? x * 8388608.0f : x);
    const uint32_t shifted = u - 0x3f3504f3u;                       // the mantissa to [sqrt(1/2), sqrt(2))
    const float e = float(int32_t(shifted) >> 23) - (tiny ? 23.0f : 0.0f);
    const float m = floatOf((shifted & 0x7fffffu) + 0x3f3504f3u);
    const float s = (m - 1.0f) / (m + 1.0f), z = s * s;
    const float p = s * fused(z, fused(z, fused(z, fused(z, 0.320598897975324f, 0.412198583111132f), 0.577078016355585f), 0.961796693925976f), 2.885390081777927f);
    float r = e + p;
    r = x == 0.0f ? -INFINITY : r;
    r = x == INFINITY ? INFINITY : r;
    return x < 0.0f || x != x ? NAN : r;
}
inline float exp2Of(float x) {
    const float c = __builtin_fminf(__builtin_fmaxf(x, -151.0f), 129.0f);
    const float n = __builtin_rintf(c), f = c - n;
    const float p = fused(f, fused(f, fused(f, fused(f, fused(f, fused(f, 0.000154035303933816f, 0.00133335581464284f), 0.00961812910762848f), 0.0555041086648216f),
                                                   0.240226506959101f), 0.693147180559945f), 1.0f);
    // 2^n in two halves, so that neither leaves a float's range
    const int32_t k = int32_t(n), h = k >> 1;
    const float r = p * floatOf(uint32_t(h + 127) << 23) * floatOf(uint32_t(k - h + 127) << 23);
    return x != x ? x : r;
}
// sin of x (quarter 0) or cos of it (quarter 1), for |x| a few thousand at most
inline float sinOf(float x, int32_t quarter) {
    const float q = __builtin_rintf(x * 0.636619772367581f);
    const float r = fused(-q, 7.549789948768648e-8f, fused(-q, 4.837512969970703125e-4f, fused(-q, 1.5703125f, x)));
    const float z = r * r;
    const float s = fused(r * z, fused(z, fused(z, -1.9515295891e-4f, 8.3321608736e-3f), -1.6666654611e-1f), r);
    const float c = fused(z * z, fused(z, fused(z, 2.443315711809948e-5f, -1.388731625493765e-3f), 4.166664568298827e-2f), fused(-0.5f, z, 1.0f));
    const int32_t k = int32_t(q) + quarter;
    const float v = k & 1 ? c : s;
    return k & 2 ? -v : v;
}

inline float belowOne(float x) { return x >= 1.0f ? 0x1.fffffep-1f : x; }
inline int32_t toInt(float x) {
    const float c = __builtin_fminf(__builtin_fmaxf(x, -2147483648.0f), 2147483520.0f);
    const int32_t r = x >= 2147483648.0f ? INT32_MAX : int32_t(c);
    return x != x ? 0 : r;
}
inline uint32_t toUint(float x) {
    // (compared, for a NaN: the larger of 0 and a signalling one is a NaN still)
    const float c = x > 0.0f ? __builtin_fminf(x, 4294967040.0f) : 0.0f;
    return x >= 4294967296.0f ? UINT32_MAX : uint32_t(c);
}

inline uint32_t loadAt(const uint8_t* p, uint32_t width) {
    if (width == 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        return v;
    }
    if (width == 2) {
        uint16_t v;
        memcpy(&v, p, 2);
        return v;
    }
    return *p;
}
inline void storeAt(uint8_t* p, uint32_t width, uint32_t v) {
    if (width == 4) {
        memcpy(p, &v, 4);
    } else if (width == 2) {
        const uint16_t h = uint16_t(v);
        memcpy(p, &h, 2);
    } else {
        *p = uint8_t(v);
    }
}

// loads of the lanes of MASK at AT[lane] + CONSTANT, zero outside the buffer (Metal leaves it undefined; here it is never another allocation's)
inline void loadLanes(uint32_t* __restrict d, const uint8_t* data, uint64_t bytes, const uint32_t* at, uint32_t constant, uint32_t width, uint32_t mask) {
    if (data == nullptr) bytes = 0;
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const uint64_t o = uint32_t(at[i] + constant);
        d[i] = o + width <= bytes ? loadAt(data + o, width) : 0;
    }
}
inline void storeLanes(uint8_t* data, uint64_t bytes, const uint32_t* at, uint32_t constant, uint32_t width, const uint32_t* v, uint32_t mask) {
    if (data == nullptr) return;
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const uint64_t o = uint32_t(at[i] + constant);
        if (o + width <= bytes) storeAt(data + o, width, v[i]);
    }
}

uint32_t atomicOn(uint32_t* p, uint32_t op, uint32_t v, uint32_t expected) {
    switch (op) {
    case kAtomicAdd: return __atomic_fetch_add(p, v, __ATOMIC_RELAXED);
    case kAtomicAnd: return __atomic_fetch_and(p, v, __ATOMIC_RELAXED);
    case kAtomicOr: return __atomic_fetch_or(p, v, __ATOMIC_RELAXED);
    case kAtomicXor: return __atomic_fetch_xor(p, v, __ATOMIC_RELAXED);
    case kAtomicXchg: return __atomic_exchange_n(p, v, __ATOMIC_RELAXED);
    case kAtomicCmpxchg: __atomic_compare_exchange_n(p, &expected, v, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED); return expected;
    default: break;
    }
    uint32_t was = __atomic_load_n(p, __ATOMIC_RELAXED), next;
    do {
        switch (op) {
        case kAtomicImin: next = int32_t(v) < int32_t(was) ? v : was; break;
        case kAtomicImax: next = int32_t(v) > int32_t(was) ? v : was; break;
        case kAtomicUmin: next = v < was ? v : was; break;
        case kAtomicUmax: next = v > was ? v : was; break;
        case kAtomicFadd: next = bitsOf(floatOf(was) + floatOf(v)); break;
        case kAtomicFmin: next = bitsOf(__builtin_fminf(floatOf(was), floatOf(v))); break;
        default: next = bitsOf(__builtin_fmaxf(floatOf(was), floatOf(v))); break;
        }
    } while (!__atomic_compare_exchange_n(p, &was, next, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return was;
}
void atomics(uint32_t* d, uint32_t op, uint8_t* data, uint64_t bytes, const uint32_t* at, uint32_t constant, const uint32_t* v, const uint32_t* expected,
             uint32_t mask) {
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const uint64_t o = uint32_t(at[i] + constant) & ~3u;
        // (a buffer bound where no word begins has none to be atomic on)
        const uint32_t was = data != nullptr && o + 4 <= bytes && (uintptr_t(data + o) & 3) == 0 ? atomicOn(reinterpret_cast<uint32_t*>(data + o), op, v[i], expected ? expected[i] : 0) : 0;
        if (d != nullptr) d[i] = was;
    }
}

uint32_t reduced(uint32_t op, uint32_t a, uint32_t b) {
    switch (op) {
    case kRedIadd: return a + b;
    case kRedImul: return a * b;
    case kRedFadd: return bitsOf(floatOf(a) + floatOf(b));
    case kRedFmul: return bitsOf(floatOf(a) * floatOf(b));
    case kRedImin: return int32_t(a) < int32_t(b) ? a : b;
    case kRedImax: return int32_t(a) > int32_t(b) ? a : b;
    case kRedUmin: return a < b ? a : b;
    case kRedUmax: return a > b ? a : b;
    case kRedFmin: return bitsOf(__builtin_fminf(floatOf(a), floatOf(b)));
    case kRedFmax: return bitsOf(__builtin_fmaxf(floatOf(a), floatOf(b)));
    case kRedAnd: return a & b;
    case kRedOr: return a | b;
    default: return a ^ b;
    }
}
uint32_t identity(uint32_t op) {
    switch (op) {
    case kRedImul: return 1;
    case kRedFmul: return bitsOf(1.0f);
    case kRedImin: return INT32_MAX;
    case kRedImax: return uint32_t(INT32_MIN);
    case kRedUmin: case kRedAnd: return ~0u;
    case kRedFmin: return bitsOf(INFINITY);
    case kRedFmax: return bitsOf(-INFINITY);
    case kRedFadd: return bitsOf(-0.0f);
    default: return 0;
    }
}

void varying(const Batch& b, uint32_t* __restrict out, uint32_t which, uint32_t how, uint32_t mask) {
    f32* __restrict d = reinterpret_cast<f32*>(out);
    if (b.one && mask == kAll && how != kFlat) {
        const VaryingSource& v = b.quads[0];
        const float* __restrict b1 = how == kLinear ? b.line1 : b.bary1;
        const float* __restrict b2 = how == kLinear ? b.line2 : b.bary2;
        const float a0 = v.at0[which], d1 = v.at1[which] - a0, d2 = v.at2[which] - a0;
        LANES d[i] = __builtin_fmaf(d2, b2[i], __builtin_fmaf(d1, b1[i], a0));
        return;
    }
    for (uint32_t q = 0; q < kQuads; q++) {
        if ((mask >> (4 * q) & 15) == 0) continue;
        const VaryingSource& v = b.quads[q];
        if (how == kFlat) {
            const uint32_t bits = bitsOf(v.flat[which]);
            for (uint32_t i = 4 * q; i < 4 * q + 4; i++) out[i] = bits;
            continue;
        }
        const float* b1 = how == kLinear ? b.line1 : b.bary1;
        const float* b2 = how == kLinear ? b.line2 : b.bary2;
        const float a0 = v.at0[which], d1 = v.at1[which] - a0, d2 = v.at2[which] - a0;
        for (uint32_t i = 4 * q; i < 4 * q + 4; i++) d[i] = __builtin_fmaf(d2, b2[i], __builtin_fmaf(d1, b1[i], a0));
    }
}

}  // namespace

const char* opName(uint32_t op) { return op < kOpCount ? kNames[op] : "?"; }
const char* opSignature(uint32_t op) { return op < kOpCount ? kSignatures[op] : ""; }

bool isProgram(const Kernel& k) { return k.words != nullptr && k.numWords >= kHeaderWords && k.words[0] == kMagic; }

bool verify(const uint32_t* w, size_t count, std::string* why) {
    auto bad = [&](const std::string& what) {
        if (why != nullptr) *why = "a program for the processor: " + what;
        return false;
    };
    if (count < kHeaderWords || w[0] != kMagic) return bad("no header");
    const ProgramHeader& h = headerOf(w);
    if (h.version != kVersion) return bad("version " + std::to_string(h.version));
    if (h.words > count || h.slots == 0 || h.slots > 1u << 16 || h.scratchBytes > 1u << 20) return bad("its sizes");
    if (h.constantAt < kHeaderWords || h.constantAt > h.words || (uint64_t(h.constantBytes) + 3) / 4 > h.words - h.constantAt) return bad("its constants");
    if (h.mainAt <= kHeaderWords || h.mainAt >= h.constantAt) return bad("where it starts");
    std::vector<uint8_t> starts(h.constantAt + 1, 0);
    for (uint32_t at = kHeaderWords; at < h.constantAt;) {
        const uint32_t op = w[at] & 0xffff, length = w[at] >> 16;
        if (op >= kOpCount || length != kLengths[op] || length > h.constantAt - at) return bad("instruction at " + std::to_string(at));
        starts[at] = 1;
        at += length;
    }
    if (!starts[h.mainAt]) return bad("where it starts");
    bool ended = false;
    // the branches and loops this instruction is in. A jump goes on where its own side ends and nowhere else: what the
    // interpreter keeps for each of them is then there when it comes to the end, and only a loop's end goes back, which is counted
    enum : uint8_t { kThen, kOtherwise, kTurn };
    struct Side {
        uint8_t kind;
        uint32_t body;                     // where it begins
        std::vector<uint32_t> goesOn;      // where the jumps out of it said its end is
    };
    std::vector<Side> sides;
    auto closes = [&](uint32_t at) {
        for (uint32_t to : sides.back().goesOn) {
            if (to != at) return false;
        }
        return true;
    };
    for (uint32_t at = kHeaderWords; at < h.constantAt;) {
        const uint32_t op = w[at] & 0xffff;
        const char* s = kSignatures[op];
        const uint32_t* a = &w[at + 1];
        if (at == h.mainAt && (!ended || !sides.empty())) return bad("the part before its start has no end");
        ended = op == kEnd;
        if (ended && !sides.empty()) return bad("ends inside a branch");
        for (uint32_t i = 0; s[i] != 0; i++) {
            const bool none = a[i] == kNoSlot;
            if ((s[i] == 'd' || s[i] == 's') && a[i] >= h.slots) return bad("a slot of " + std::string(kNames[op]));
            if ((s[i] == 'o' || s[i] == 'e') && !none && a[i] >= h.slots) return bad("a slot of " + std::string(kNames[op]));
            if (s[i] == 'j' && (a[i] >= h.constantAt || !starts[a[i]])) return bad("a jump of " + std::string(kNames[op]));
        }
        auto width = [](uint32_t x) { return x == 1 || x == 2 || x == 4; };
        // where a texture is read: one coordinate at least, and a direction whole
        auto placed = [](uint32_t flags, const uint32_t* xyz) {
            return xyz[0] != kNoSlot && ((flags >> kTexDimShift & 7) != kTexDimCube || (xyz[1] != kNoSlot && xyz[2] != kNoSlot));
        };
        bool ok = true;
        switch (op) {
        case kIf: case kLoop:
            ok = sides.size() < 64;   // (Batch::frames)
            if (!ok) break;
            sides.push_back(Side{uint8_t(op == kIf ? kThen : kTurn), at + kLengths[op], {}});
            if (op == kIf) sides.back().goesOn.push_back(a[1]);
            break;
        case kElse:
            ok = !sides.empty() && sides.back().kind == kThen && closes(at);
            if (ok) sides.back() = Side{kOtherwise, at + kLengths[op], {a[0]}};
            break;
        case kEndIf:
            ok = !sides.empty() && sides.back().kind != kTurn && closes(at);
            if (!ok) break;
            sides.pop_back();
            // (its own place, which is no jump, or the end of what the whole branch is in)
            if (a[0] != at) ok = !sides.empty();
            if (ok && a[0] != at) sides.back().goesOn.push_back(a[0]);
            break;
        case kEndLoop:
            ok = !sides.empty() && sides.back().kind == kTurn && closes(at) && a[0] == sides.back().body;
            if (ok) sides.pop_back();
            break;
        case kBreak: case kContinue: {
            ok = false;
            for (const Side& side : sides) ok = ok || side.kind == kTurn;
            break;
        }
        case kLoadUboConst: ok = a[1] < 32 && width(a[3]); break;
        case kLoadUbo: case kLoadSsbo: ok = a[1] < 32 && width(a[4]); break;
        case kStoreSsbo: ok = a[0] < 32 && width(a[3]); break;
        case kLoadShared: case kLoadScratch: case kLoadConstData: ok = width(a[3]); break;
        case kStoreShared: case kStoreScratch: ok = width(a[2]); break;
        case kSsboSize: ok = a[1] < 32; break;
        case kSsboAtomic: ok = a[1] <= kAtomicFmax && a[2] < 32; break;
        case kSharedAtomic: ok = a[1] <= kAtomicFmax; break;
        case kSystem: ok = a[1] < kSystemCount; break;
        case kAttribute: ok = a[1] < kMaxVertexAttributes * 4; break;
        case kVarying: case kVaryingAt: ok = a[1] < kMaxVaryings * 4 && a[2] <= kFlat; break;
        case kOutput: ok = a[0] < kMaxOutputs; break;
        case kTarget: ok = a[1] < kMaxColorOutputs && a[2] < 4; break;
        case kQuadSwap: ok = a[2] >= 1 && a[2] <= 3; break;
        case kReduce: ok = a[2] <= kScanExclusive && a[3] <= kRedXor; break;
        case kTex: ok = a[4] < kMaxTextureSlots && a[5] < kMaxTextureSlots && placed(a[6], &a[7]); break;
        case kTexSize: case kTexLod: ok = a[op == kTexSize ? 3 : 2] < kMaxTextureSlots && (op == kTexSize || (a[3] < kMaxTextureSlots && placed(a[4], &a[5]))); break;
        case kTexLevels: case kTexSamples: ok = a[1] < kMaxTextureSlots; break;
        case kImageLoad: ok = a[4] < kMaxTextureSlots && a[5] != kNoSlot; break;
        case kImageStore: ok = a[0] < kMaxTextureSlots && a[1] != kNoSlot; break;
        case kImageSize: ok = a[3] < kMaxTextureSlots; break;
        default: break;
        }
        if (!ok) return bad("the numbers of " + std::string(kNames[op]) + " at " + std::to_string(at));
        at += kLengths[op];
    }
    return ended ? true : bad("no end");
}

uint32_t runsAs(const uint32_t* w) {
    const ProgramHeader& h = headerOf(w);
    uint32_t r = kRunsAsKernel | kRunsAsVertex | kRunsAsFragment;
    for (uint32_t at = kHeaderWords; at < h.constantAt; at += w[at] >> 16) {
        const uint32_t op = w[at] & 0xffff;
        const bool given = op == kAttribute || op == kVarying || op == kVaryingAt || op == kTarget, waits = op == kBarrier;
        // (the part run once for many batches is run before any of them has anything of its own)
        if (at < h.mainAt && (given || waits || op == kOutput)) return 0;
        if (op == kAttribute) r &= kRunsAsVertex;
        else if (given) r &= kRunsAsFragment;
        else if (op == kOutput) r &= w[at + 1] < kMaxFragmentOutputs ? kRunsAsVertex | kRunsAsFragment : kRunsAsVertex;
    }
    return r;
}

std::string listing(const uint32_t* w, size_t count) {
    std::string out, why;
    if (!verify(w, count, &why)) return why;
    const ProgramHeader& h = headerOf(w);
    out = std::to_string(h.instructions) + " instructions, " + std::to_string(h.slots) + " slots, flags " + std::to_string(h.flags) + "\n";
    uint32_t depth = 0;
    for (uint32_t at = kHeaderWords; at < h.constantAt;) {
        const uint32_t op = w[at] & 0xffff;
        if (at == h.mainAt) out += "main:\n";
        if (op == kElse || op == kEndIf || op == kEndLoop) depth--;
        out += std::to_string(at) + ":\t" + std::string(2 * depth, ' ') + (kNames[op] + 1);
        for (uint32_t i = 0; kSignatures[op][i] != 0; i++) {
            const uint32_t v = w[at + 1 + i];
            char t[32];
            const char s = kSignatures[op][i];
            if (s == 'i') snprintf(t, sizeof t, op == kConst ? " %#x" : " %u", v);
            else if (s == 'j') snprintf(t, sizeof t, " ->%u", v);
            else if (v == kNoSlot) snprintf(t, sizeof t, " -");
            else snprintf(t, sizeof t, " r%u", v);
            out += t;
        }
        out += "\n";
        if (op == kIf || op == kElse || op == kLoop) depth++;
        at += kLengths[op];
    }
    return out;
}

void start(Batch& b) {
    b.pc = headerOf(b.words).mainAt;
    b.mask = b.active;
    b.depth = 0;
    b.killed = 0;
    b.turns = 0;
}

void runPreamble(Batch& b) {
    b.pc = kHeaderWords;
    b.mask = kAll;
    b.active = kAll;
    b.depth = 0;
    b.turns = 0;
    run(b);
}

#define D(n) (slots + size_t(pc[n]) * kLanes)
#define OPT(n) (pc[n] == kNoSlot ? nullptr : slots + size_t(pc[n]) * kLanes)

// the instruction at PC, one of a texture or an image: false for any other
bool texture(Batch& b, const uint32_t* pc, uint32_t mask) {
    uint32_t* const slots = b.slots;
    const Environment& env = *b.env;
    switch (*pc & 0xffff) {
    case kTex: {
        uint32_t out[4][kLanes];
        TexCall c;
        c.flags = pc[7];
        c.x = OPT(8), c.y = OPT(9), c.z = OPT(10), c.layer = OPT(11), c.lod = OPT(12), c.reference = OPT(13);
        for (uint32_t k = 0; k < 3; k++) c.dx[k] = OPT(14 + k), c.dy[k] = OPT(17 + k), c.offset[k] = OPT(20 + k);
        c.sample = OPT(23);
        sample(env.textures[pc[5]], env.samplers[pc[6]], c, mask, out);
        for (uint32_t k = 0; k < 4; k++) {
            if (pc[1 + k] != kNoSlot) memcpy(D(1 + k), out[k], sizeof out[k]);
        }
        break;
    }
    case kTexSize: {
        const TextureView& t = env.textures[pc[4]];
        const uint32_t* lod = OPT(5);
        for (uint32_t k = 0; k < 3; k++) {
            if (pc[1 + k] == kNoSlot) continue;
            uint32_t* d = D(1 + k);
            LANES {
                const uint32_t l = lod ? (lod[i] < t.levels ? lod[i] : t.levels - 1) : 0;
                const uint32_t size[3] = {t.level[l].width, t.level[l].height,
                                          t.type == TextureType::k3D ? (t.depth >> l ? t.depth >> l : 1) : t.type == TextureType::kCubeArray ? t.depth / 6 : t.depth};
                // a 1D array is (width, layers)
                d[i] = t.data == nullptr ? 0 : size[t.type == TextureType::k1DArray && k == 1 ? 2 : k];
            }
        }
        break;
    }
    case kTexLevels: { uint32_t* d = D(1); const TextureView& t = env.textures[pc[2]]; const uint32_t v = t.data ? t.levels : 0; LANES d[i] = v; break; }
    case kTexSamples: { uint32_t* d = D(1); const uint32_t v = env.textures[pc[2]].samples; LANES d[i] = v; break; }
    case kTexLod: {
        uint32_t out[2][kLanes];
        const uint32_t* at[3] = {OPT(6), OPT(7), OPT(8)};
        sampleLod(env.textures[pc[3]], env.samplers[pc[4]], at, pc[5], mask, out);
        for (uint32_t k = 0; k < 2; k++) {
            if (pc[1 + k] != kNoSlot) memcpy(D(1 + k), out[k], sizeof out[k]);
        }
        break;
    }
    case kImageLoad: {
        uint32_t out[4][kLanes];
        imageLoad(env.textures[pc[5]], OPT(6), OPT(7), OPT(8), OPT(9), mask, out);
        for (uint32_t k = 0; k < 4; k++) {
            if (pc[1 + k] != kNoSlot) memcpy(D(1 + k), out[k], sizeof out[k]);
        }
        break;
    }
    case kImageStore: {
        uint32_t in[4][kLanes] = {};
        for (uint32_t k = 0; k < 4; k++) {
            if (pc[5 + k] != kNoSlot) memcpy(in[k], D(5 + k), sizeof in[k]);
        }
        imageStore(env.textures[pc[1]], OPT(2), OPT(3), OPT(4), mask & b.covered, in);
        break;
    }
    case kImageSize: {
        const TextureView& t = env.textures[pc[4]];
        for (uint32_t k = 0; k < 3; k++) {
            if (pc[1 + k] == kNoSlot) continue;
            uint32_t* d = D(1 + k);
            const uint32_t size[3] = {t.width, t.height, t.type == TextureType::kCubeArray ? t.depth / 6 : t.depth};
            const uint32_t v = t.data ? size[t.type == TextureType::k1DArray && k == 1 ? 2 : k] : 0;
            LANES d[i] = v;
        }
        break;
    }
    default: return false;
    }
    return true;
}

bool runCpp(Batch& b) {
    const uint32_t* const words = b.words;
    uint32_t* const slots = b.slots;
    const Environment& env = *b.env;
    const uint32_t* pc = words + b.pc;
    uint32_t mask = b.mask, depth = b.depth;

#define UU(op, e) case op: { uint32_t* __restrict d = D(1); const uint32_t* a = D(2); LANES d[i] = (e); break; }
#define UUU(op, e) case op: { uint32_t* __restrict d = D(1); const uint32_t *a = D(2), *c = D(3); LANES d[i] = (e); break; }
#define II(op, e) case op: { i32* __restrict d = (i32*)D(1); const i32 *a = (const i32*)D(2), *c = (const i32*)D(3); LANES d[i] = (e); break; }
#define UII(op, e) case op: { uint32_t* __restrict d = D(1); const i32 *a = (const i32*)D(2), *c = (const i32*)D(3); LANES d[i] = (e); break; }
#define FF(op, e) case op: { f32* __restrict d = (f32*)D(1); const f32* a = (const f32*)D(2); LANES d[i] = (e); break; }
#define FFF(op, e) case op: { f32* __restrict d = (f32*)D(1); const f32 *a = (const f32*)D(2), *c = (const f32*)D(3); LANES d[i] = (e); break; }
#define UFF(op, e) case op: { uint32_t* __restrict d = D(1); const f32 *a = (const f32*)D(2), *c = (const f32*)D(3); LANES d[i] = (e); break; }
#define UI(op, e) case op: { uint32_t* __restrict d = D(1); const uint32_t* a = D(2); const uint32_t k = pc[3]; LANES d[i] = (e); break; }

    for (;;) {
        const uint32_t op = *pc & 0xffff, length = *pc >> 16;
        switch (op) {
        case kConst: { uint32_t* d = D(1); const uint32_t v = pc[2]; LANES d[i] = v; break; }
        UU(kMov, a[i])
        case kMerge: {
            uint32_t* __restrict d = D(1);
            const uint32_t* a = D(2);
            if (mask == kAll) {
                LANES d[i] = a[i];
            } else {
                for (uint32_t m = mask; m != 0; m &= m - 1) {
                    const uint32_t i = uint32_t(__builtin_ctz(m));
                    d[i] = a[i];
                }
            }
            break;
        }
        case kSelect: {
            uint32_t* __restrict d = D(1);
            const uint32_t *c = D(2), *x = D(3), *y = D(4);
            LANES d[i] = (c[i] & x[i]) | (~c[i] & y[i]);
            break;
        }
        FFF(kFadd, a[i] + c[i])
        FFF(kFsub, a[i] - c[i])
        FFF(kFmul, a[i] * c[i])
        FFF(kFdiv, a[i] / c[i])
        case kFfma: {
            f32* __restrict d = (f32*)D(1);
            const f32 *x = (const f32*)D(2), *y = (const f32*)D(3), *z = (const f32*)D(4);
            LANES d[i] = __builtin_fmaf(x[i], y[i], z[i]);
            break;
        }
        UU(kFneg, a[i] ^ 0x80000000u)
        UU(kFabs, a[i] & 0x7fffffffu)
        FF(kFsat, a[i] > 0.0f ? __builtin_fminf(a[i], 1.0f) : 0.0f)
        FFF(kFmin, __builtin_fminf(a[i], c[i]))
        FFF(kFmax, __builtin_fmaxf(a[i], c[i]))
        FF(kFsqrt, __builtin_sqrtf(a[i]))
        FF(kFrsq, 1.0f / __builtin_sqrtf(a[i]))
        FF(kFrcp, 1.0f / a[i])
        FF(kFfloor, __builtin_floorf(a[i]))
        FF(kFceil, __builtin_ceilf(a[i]))
        FF(kFtrunc, __builtin_truncf(a[i]))
        FF(kFround, __builtin_rintf(a[i]))
        // (below 1 always, as Metal says: a hair below a whole number is rounded up to it)
        FF(kFfract, belowOne(a[i] - __builtin_floorf(a[i])))
        FF(kFsign, a[i] > 0.0f ? 1.0f : a[i] < 0.0f ? -1.0f : 0.0f)
        FF(kFexp2, exp2Of(a[i]))
        FF(kFlog2, log2Of(a[i]))
        case kFsin: case kFcos: {
            f32* __restrict d = (f32*)D(1);
            const f32* a = (const f32*)D(2);
            const int32_t quarter = op == kFcos;
            uint32_t far = 0;   // (a NaN is as large as any)
            LANES far |= (bitsOf(a[i]) & 0x7fffffffu) >= 0x46000000u ? 1u : 0u;
            if (far == 0) {
                LANES d[i] = sinOf(a[i], quarter);
            } else {
                LANES d[i] = quarter ? cosf(a[i]) : sinf(a[i]);
            }
            break;
        }
        UFF(kFlt, a[i] < c[i] ? ~0u : 0u)
        UFF(kFge, a[i] >= c[i] ? ~0u : 0u)
        UFF(kFeq, a[i] == c[i] ? ~0u : 0u)
        UFF(kFneu, a[i] != c[i] ? ~0u : 0u)
        UUU(kIadd, a[i] + c[i])
        UUU(kIsub, a[i] - c[i])
        UUU(kImul, a[i] * c[i])
        II(kIdiv, c[i] == 0 ? 0 : c[i] == -1 ? int32_t(0u - uint32_t(a[i])) : a[i] / c[i])
        II(kIrem, c[i] == 0 || c[i] == -1 ? 0 : a[i] % c[i])
        case kImod: {
            i32* __restrict d = (i32*)D(1);
            const i32 *a = (const i32*)D(2), *c = (const i32*)D(3);
            LANES {
                const int32_t r = c[i] == 0 || c[i] == -1 ? 0 : a[i] % c[i];
                d[i] = r != 0 && (r ^ c[i]) < 0 ? r + c[i] : r;
            }
            break;
        }
        UUU(kUdiv, c[i] == 0 ? 0 : a[i] / c[i])
        UUU(kUmod, c[i] == 0 ? 0 : a[i] % c[i])
        UU(kIneg, 0u - a[i])
        UU(kIabs, int32_t(a[i]) < 0 ? 0u - a[i] : a[i])
        II(kImin, a[i] < c[i] ? a[i] : c[i])
        II(kImax, a[i] > c[i] ? a[i] : c[i])
        UUU(kUmin, a[i] < c[i] ? a[i] : c[i])
        UUU(kUmax, a[i] > c[i] ? a[i] : c[i])
        UII(kIlt, a[i] < c[i] ? ~0u : 0u)
        UII(kIge, a[i] >= c[i] ? ~0u : 0u)
        UUU(kUlt, a[i] < c[i] ? ~0u : 0u)
        UUU(kUge, a[i] >= c[i] ? ~0u : 0u)
        UUU(kIeq, a[i] == c[i] ? ~0u : 0u)
        UUU(kIne, a[i] != c[i] ? ~0u : 0u)
        UUU(kIand, a[i] & c[i])
        UUU(kIor, a[i] | c[i])
        UUU(kIxor, a[i] ^ c[i])
        UU(kInot, ~a[i])
        UUU(kIshl, a[i] << (c[i] & 31))
        UUU(kIshr, uint32_t(int32_t(a[i]) >> (c[i] & 31)))
        UUU(kUshr, a[i] >> (c[i] & 31))
        UUU(kImulHigh, uint32_t(uint64_t(int64_t(int32_t(a[i])) * int32_t(c[i])) >> 32))
        UUU(kUmulHigh, uint32_t(uint64_t(a[i]) * c[i] >> 32))
        UU(kBitCount, uint32_t(__builtin_popcount(a[i])))
        UU(kBitReverse, __builtin_bitreverse32(a[i]))
        UU(kUfindMsb, a[i] == 0 ? ~0u : 31u - uint32_t(__builtin_clz(a[i] | 0)))
        case kIfindMsb: {
            uint32_t* __restrict d = D(1);
            const uint32_t* a = D(2);
            LANES {
                const uint32_t v = int32_t(a[i]) < 0 ? ~a[i] : a[i];
                d[i] = v == 0 ? ~0u : 31u - uint32_t(__builtin_clz(v));
            }
            break;
        }
        UU(kFindLsb, a[i] == 0 ? ~0u : uint32_t(__builtin_ctz(a[i])))
        UI(kIaddI, a[i] + k)
        UI(kIandI, a[i] & k)
        UI(kIshlI, a[i] << (k & 31))
        UI(kUshrI, a[i] >> (k & 31))
        UI(kIshrI, uint32_t(int32_t(a[i]) >> (k & 31)))
        case kF2i: { i32* __restrict d = (i32*)D(1); const f32* a = (const f32*)D(2); LANES d[i] = toInt(a[i]); break; }
        case kF2u: { uint32_t* __restrict d = D(1); const f32* a = (const f32*)D(2); LANES d[i] = toUint(a[i]); break; }
        case kI2f: { f32* __restrict d = (f32*)D(1); const i32* a = (const i32*)D(2); LANES d[i] = float(a[i]); break; }
        case kU2f: { f32* __restrict d = (f32*)D(1); const uint32_t* a = D(2); LANES d[i] = float(a[i]); break; }
        case kF2h: { uint32_t* __restrict d = D(1); const f32* a = (const f32*)D(2); LANES d[i] = half::ofFloat(a[i]); break; }
        case kH2f: { f32* __restrict d = (f32*)D(1); const uint32_t* a = D(2); LANES d[i] = half::toFloat(a[i]); break; }
        UU(kSext8, uint32_t(int32_t(int8_t(a[i]))))
        UU(kSext16, uint32_t(int32_t(int16_t(a[i]))))

        // A branch keeps the lanes that take the other side and those that meet after it; a break or a continue takes
        // its lanes out of every branch between it and its loop, so that they do not come back at the branch's end
        case kIf: {
            const uint32_t* c = D(1);
            uint32_t taken = 0;
            LANES taken |= (c[i] & 1u) << i;
            b.frames[depth++] = {mask & ~taken, mask, 0};
            mask &= taken;
            if (mask == 0) {
                pc = words + pc[2];
                continue;
            }
            break;
        }
        case kElse:
            mask = b.frames[depth - 1].other;
            b.frames[depth - 1].other = 0;
            if (mask == 0) {
                pc = words + pc[1];
                continue;
            }
            break;
        case kEndIf:
            mask = b.frames[--depth].joined;
            // nothing left of this side: on to the end of what it is in
            if (mask == 0 && pc[1] != uint32_t(pc - words)) {
                pc = words + pc[1];
                continue;
            }
            break;
        case kLoop: b.frames[depth++] = {0, mask, 1}; break;
        case kEndLoop: {
            Batch::Frame& f = b.frames[depth - 1];
            mask |= f.other;
            f.other = 0;
            if (mask != 0 && ++b.turns < kMaxTurns) {
                pc = words + pc[1];
                continue;
            }
            mask = f.joined;
            depth--;
            break;
        }
        case kBreak: case kContinue: {
            uint32_t d = depth;
            while (b.frames[--d].kind == 0) {
                b.frames[d].other &= ~mask;
                b.frames[d].joined &= ~mask;
            }
            if (op == kContinue) b.frames[d].other |= mask;
            mask = 0;
            break;
        }
        case kBarrier:
            b.pc = uint32_t(pc - words) + length;
            b.mask = mask;
            b.depth = depth;
            return true;
        case kKill: case kKillIf: {
            uint32_t gone = mask;
            if (op == kKillIf) {
                const uint32_t* c = D(1);
                uint32_t taken = 0;
                LANES taken |= (c[i] & 1u) << i;
                gone &= taken;
            }
            b.killed |= gone;
            b.covered &= ~gone;
            if ((b.covered & b.active) == 0) return false;   // every pixel of the batch is gone: nobody sees the rest
            break;
        }
        case kEnd: return false;

        case kLoadUboConst: {
            uint32_t* d = D(1);
            const BufferView& v = env.ubos[pc[2]];
            const uint64_t at = pc[3];
            const uint32_t x = v.data != nullptr && at + pc[4] <= v.bytes ? loadAt(v.data + at, pc[4]) : 0;
            LANES d[i] = x;
            break;
        }
        case kLoadUbo: { const BufferView& v = env.ubos[pc[2]]; loadLanes(D(1), v.data, v.bytes, D(3), pc[4], pc[5], mask); break; }
        case kLoadSsbo: { const BufferView& v = env.ssbos[pc[2]]; loadLanes(D(1), v.data, v.bytes, D(3), pc[4], pc[5], mask); break; }
        case kStoreSsbo: { const BufferView& v = env.ssbos[pc[1]]; storeLanes(v.data, v.bytes, D(2), pc[3], pc[4], D(5), mask & b.covered); break; }
        case kLoadShared: loadLanes(D(1), b.shared, b.sharedBytes, D(2), pc[3], pc[4], mask); break;
        case kStoreShared: storeLanes(b.shared, b.sharedBytes, D(1), pc[2], pc[3], D(4), mask); break;
        case kLoadScratch: case kStoreScratch: {
            const uint32_t bytes = headerOf(words).scratchBytes;
            const bool load = op == kLoadScratch;
            const uint32_t *at = load ? D(2) : D(1), constant = load ? pc[3] : pc[2], width = load ? pc[4] : pc[3];
            uint32_t* v = load ? D(1) : D(4);
            for (uint32_t m = mask; m != 0; m &= m - 1) {
                const uint32_t i = uint32_t(__builtin_ctz(m));
                const uint64_t o = uint32_t(at[i] + constant);
                uint8_t* p = b.scratch + size_t(i) * bytes + o;
                if (o + width > bytes) {
                    if (load) v[i] = 0;
                } else if (load) {
                    v[i] = loadAt(p, width);
                } else {
                    storeAt(p, width, v[i]);
                }
            }
            break;
        }
        case kLoadConstData: {
            const ProgramHeader& h = headerOf(words);
            loadLanes(D(1), reinterpret_cast<const uint8_t*>(words + h.constantAt), h.constantBytes, D(2), pc[3], pc[4], mask);
            break;
        }
        case kSsboSize: { uint32_t* d = D(1); const uint64_t n = env.ssbos[pc[2]].bytes; const uint32_t v = n > ~0u ? ~0u : uint32_t(n); LANES d[i] = v; break; }
        case kSsboAtomic: { const BufferView& v = env.ssbos[pc[3]]; atomics(OPT(1), pc[2], v.data, v.bytes, D(4), pc[5], D(6), OPT(7), mask & b.covered); break; }
        case kSharedAtomic: atomics(OPT(1), pc[2], b.shared, b.sharedBytes, D(3), pc[4], D(5), OPT(6), mask); break;

        case kSystem: memcpy(D(1), b.system[pc[2]], 4 * kLanes); break;
        case kAttribute: memcpy(D(1), b.attributes[pc[2]], 4 * kLanes); break;
        case kVarying: varying(b, D(1), pc[2], pc[3], mask); break;
        case kVaryingAt: {
            // at an offset from the pixel's centre: along the plane the varying lies on
            f32* __restrict d = (f32*)D(1);
            const uint32_t which = pc[2], how = pc[3];
            const f32 *x = (const f32*)D(4), *y = (const f32*)D(5);
            if (how == kFlat) {
                varying(b, D(1), which, kFlat, mask);
                break;
            }
            const uint32_t l = how == kLinear ? 2 : 0;
            const float *b1 = how == kLinear ? b.line1 : b.bary1, *b2 = how == kLinear ? b.line2 : b.bary2;
            LANES {
                const VaryingSource& v = b.quads[i / 4];
                if (!(mask >> i & 1)) continue;
                const float p = fused(b.baryDy[l][i], y[i], fused(b.baryDx[l][i], x[i], b1[i])), q = fused(b.baryDy[l + 1][i], y[i], fused(b.baryDx[l + 1][i], x[i], b2[i]));
                d[i] = fused(v.at2[which] - v.at0[which], q, fused(v.at1[which] - v.at0[which], p, v.at0[which]));
            }
            break;
        }
        case kOutput: {
            uint32_t* __restrict d = b.outputs[pc[1]];
            const uint32_t* a = D(2);
            if (mask == kAll) {
                LANES d[i] = a[i];
            } else {
                LANES d[i] = mask >> i & 1 ? a[i] : d[i];
            }
            break;
        }
        case kTarget: memcpy(D(1), b.targets[4 * pc[2] + pc[3]], 4 * kLanes); break;
        case kDdx: case kDdy: {
            f32* __restrict d = (f32*)D(1);
            const f32* a = (const f32*)D(2);
            for (uint32_t q = 0; q < kLanes; q += 4) {
                if (op == kDdx) {
                    d[q] = d[q + 1] = a[q + 1] - a[q];
                    d[q + 2] = d[q + 3] = a[q + 3] - a[q + 2];
                } else {
                    d[q] = d[q + 2] = a[q + 2] - a[q];
                    d[q + 1] = d[q + 3] = a[q + 3] - a[q + 1];
                }
            }
            break;
        }

        case kVoteAny: case kVoteAll: case kBallot: {
            uint32_t* d = D(1);
            const uint32_t* a = D(2);
            uint32_t yes = 0;
            LANES yes |= (a[i] & 1u) << i;
            yes &= mask;
            const uint32_t v = op == kBallot ? yes : (op == kVoteAny ? yes != 0 : yes == mask) ? ~0u : 0u;
            LANES d[i] = v;
            break;
        }
        case kElect: { uint32_t* d = D(1); const uint32_t first = mask ? uint32_t(__builtin_ctz(mask)) : 0; LANES d[i] = i == first ? ~0u : 0u; break; }
        case kReadFirst: { uint32_t* d = D(1); const uint32_t v = D(2)[mask ? __builtin_ctz(mask) : 0]; LANES d[i] = v; break; }
        // (from a copy: the slot written may be the one read)
        case kShuffle: { uint32_t a[kLanes], *d = D(1); const uint32_t* c = D(3); memcpy(a, D(2), sizeof a); LANES d[i] = a[c[i] & (kLanes - 1)]; break; }
        case kQuadSwap: { uint32_t a[kLanes], *d = D(1); const uint32_t by = pc[3]; memcpy(a, D(2), sizeof a); LANES d[i] = a[i ^ by]; break; }
        case kQuadRead: { uint32_t a[kLanes], *d = D(1); const uint32_t* c = D(3); memcpy(a, D(2), sizeof a); LANES d[i] = a[(i & ~3u) | (c[i] & 3)]; break; }
        case kReduce: {
            uint32_t* __restrict d = D(1);
            const uint32_t* a = D(2);
            const uint32_t kind = pc[3], how = pc[4], cluster = pc[5] == 0 || pc[5] > kLanes ? kLanes : pc[5];
            for (uint32_t from = 0; from < kLanes; from += cluster) {
                uint32_t so = identity(how);
                for (uint32_t i = from; i < from + cluster && i < kLanes; i++) {
                    if (!(mask >> i & 1)) continue;
                    const uint32_t v = a[i];
                    if (kind == kScanExclusive) d[i] = so;
                    so = reduced(how, so, v);
                    if (kind == kScanInclusive) d[i] = so;
                }
                if (kind == kReduceAll) {
                    for (uint32_t i = from; i < from + cluster && i < kLanes; i++) d[i] = so;
                }
            }
            break;
        }

        default:
            if (!texture(b, pc, mask)) return false;
            break;
        }
        pc += length;
    }
}

#ifndef ARCTURUS_ENGINE_RUST
bool run(Batch& b) { return runCpp(b); }
#endif

}  // namespace arcturus::engine::cpu

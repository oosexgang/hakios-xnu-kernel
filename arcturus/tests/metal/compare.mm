// The processor's executor (cpu.hpp) against this Mac's own GPU. Every shader here is written below in Metal's language;
// Metal compiles it and hands its AIR over, the engine compiles that AIR, both run it on the same buffers and textures, and
// the results are compared. macOS only, and needs the compiler in the build: `make compare MESA=1`.
//
// SPDX-License-Identifier: MIT
#import <Metal/Metal.h>
#include <objc/message.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "arcturus-engine/arcturus_engine.h"
#include "core/job_transport.hpp"
#include "tests/spirv/read_back.hpp"
#include "tests/vulkan/driver.hpp"

namespace {
id<MTLDevice> gMetal;
id<MTLCommandQueue> gMetalQueue;
arcturus_engine_device* gDevice;
arcturus_engine_queue* gQueue;
const char* gOnly = nullptr;
int gRan = 0, gFailed = 0;

NSData* airOf(id<MTLFunction> f) { return ((NSData * (*)(id, SEL)) objc_msgSend)(f, sel_registerName("bitcodeData")); }
id<MTLLibrary> library(const std::string& source, const char* name) {
    NSError* e = nil;
    MTLCompileOptions* o = [MTLCompileOptions new];
    id<MTLLibrary> l = [gMetal newLibraryWithSource:[NSString stringWithUTF8String:("#include <metal_stdlib>\nusing namespace metal;\n" + source).c_str()]
                                            options:o error:&e];
    if (l == nil) std::printf("FAIL %s: Metal: %s\n", name, e.description.UTF8String), gFailed++;
    return l;
}
bool wanted(const char* name) {
    if (gOnly != nullptr && strstr(name, gOnly) == nullptr) return false;
#ifdef ARCTURUS_ENGINE_RUST
    arcturus::engine::vulkan::test::scene(name);
#endif
    return true;
}
void result(const char* name, size_t wrong, size_t of, const std::string& first) {
    gRan++;
    if (wrong) gFailed++;
    std::printf("%s %s", wrong ? "FAIL" : "ok  ", name);
    if (wrong) std::printf(": %zu of %zu, first %s", wrong, of, first.c_str());
    std::printf("\n");
}
void refused(const char* name, const char* what) {
    std::printf("FAIL %s: %s: %s\n", name, what, arcturus_engine_error());
    gRan++, gFailed++;
}

// one buffer, or one texture, held twice: Metal's and the engine's, with the same bytes to begin with
struct Both {
    id<MTLBuffer> metal = nil;
    arcturus_engine_buffer* ours = nullptr;
    size_t size = 0;
    Both() = default;
    Both(const void* bytes, size_t n) : size(n) {
        metal = [gMetal newBufferWithLength:n options:MTLResourceStorageModeShared];
        ours = arcturus_engine_buffer_new(gDevice, n);
        if (bytes != nullptr) memcpy(metal.contents, bytes, n), memcpy(arcturus_engine_buffer_contents(ours), bytes, n);
        else memset(metal.contents, 0, n);
    }
    template <typename T> const T* a() const { return static_cast<const T*>(metal.contents); }
    template <typename T> const T* b() const { return static_cast<const T*>(arcturus_engine_buffer_contents(ours)); }
};

struct Kernel {
    id<MTLComputePipelineState> metal = nil;
    arcturus_engine_kernel* ours = nullptr;
};
Kernel kernel(const std::string& source, const char* name) {
    Kernel k;
    id<MTLLibrary> l = library(source, name);
    if (l == nil) return k;
    id<MTLFunction> f = [l newFunctionWithName:@"k"];
    NSError* e = nil;
    k.metal = [gMetal newComputePipelineStateWithFunction:f error:&e];
    NSData* air = airOf(f);
    k.ours = arcturus_engine_kernel_compile_bitcode(air.bytes, air.length);
    if (k.ours == nullptr) refused(name, "compile");
    return k;
}

std::vector<float> gFloats;
std::vector<uint32_t> gInts;
constexpr uint32_t kThreads = 4096;

uint32_t as_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
float asFloat(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
double errorOf(uint32_t a, uint32_t b, bool isFloat) {
    if (a == b) return 0;
    if (!isFloat) return 1e30;
    const double x = asFloat(a), y = asFloat(b);
    if (std::isnan(x) && std::isnan(y)) return 0;
    if (std::isnan(x) != std::isnan(y) || std::isinf(x) != std::isinf(y)) return 1e30;
    if (std::isinf(x)) return x == y ? 0 : 1e30;
    return std::fabs(x - y) / std::max(1.0, std::fabs(x));
}

// each expression of three floats (x, y, z), three words (i, j, n) or both, one result a thread
void expressions(const char* name, bool isFloat, double tolerance, const std::vector<std::string>& list) {
    if (!wanted(name)) return;
    const uint32_t N = uint32_t(list.size());
    std::string body;
    for (uint32_t k = 0; k < N; k++) {
        body += "  o[t * " + std::to_string(N) + " + " + std::to_string(k) + "] = " + (isFloat ? "as_type<uint>(float(" : "uint((") + list[k] + "));\n";
    }
    const Kernel k = kernel("kernel void k(device const float *f [[buffer(0)]], device const uint *w [[buffer(1)]], device uint *o [[buffer(2)]], uint t [[thread_position_in_grid]]) {\n"
                            "  float x = f[t * 3], y = f[t * 3 + 1], z = f[t * 3 + 2]; uint i = w[t * 3], j = w[t * 3 + 1], n = w[t * 3 + 2];\n"
                            "  (void)x; (void)y; (void)z; (void)i; (void)j; (void)n;\n" + body + "}\n", name);
    if (k.ours == nullptr) return;
    Both f(gFloats.data(), gFloats.size() * 4), w(gInts.data(), gInts.size() * 4), o(nullptr, kThreads * N * 4);
    id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:k.metal];
    [e setBuffer:f.metal offset:0 atIndex:0], [e setBuffer:w.metal offset:0 atIndex:1], [e setBuffer:o.metal offset:0 atIndex:2];
    [e dispatchThreadgroups:MTLSizeMake(kThreads / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding], [cb commit], [cb waitUntilCompleted];
    arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
    const unsigned groups[3] = {kThreads / 64, 1, 1}, local[3] = {64, 1, 1};
    arcturus_engine_buffer* buffers[3] = {f.ours, w.ours, o.ours};
    const uint64_t offsets[3] = {0, 0, 0};
    const int ok = arcturus_engine_cb_dispatch(mine, k.ours, groups, local, buffers, offsets, 3);
    if (ok != 0) return refused(name, "dispatch");
    arcturus_engine_cb_commit(mine, nullptr, nullptr);
    arcturus_engine_cb_wait(mine);
    for (uint32_t x = 0; x < N; x++) {
        size_t wrong = 0;
        double worst = 0;
        std::string first;
        for (uint32_t t = 0; t < kThreads; t++) {
            const uint32_t a = o.a<uint32_t>()[t * N + x], b = o.b<uint32_t>()[t * N + x];
            const double error = errorOf(a, b, isFloat);
            if (error <= tolerance) continue;
            if (error > worst) {
                worst = error;
                char text[400];
                if (isFloat) snprintf(text, sizeof text, "x %g y %g z %g i %#x j %#x n %#x: Metal %.9g, here %.9g", gFloats[t * 3], gFloats[t * 3 + 1], gFloats[t * 3 + 2], gInts[t * 3], gInts[t * 3 + 1], gInts[t * 3 + 2], asFloat(a), asFloat(b));
                else snprintf(text, sizeof text, "x %g y %g z %g i %#x j %#x n %#x: Metal %#x, here %#x", gFloats[t * 3], gFloats[t * 3 + 1], gFloats[t * 3 + 2], gInts[t * 3], gInts[t * 3 + 1], gInts[t * 3 + 2], a, b);
                first = text;
            }
            wrong++;
        }
        if (wrong) std::printf("       %s\n", list[x].c_str()), result(name, wrong, kThreads, first);
    }
    result(name, 0, 0, "");
}

void arithmetic() {
    expressions("float", true, 5e-5, {
        "x + y", "x - y", "x * y", "x / y", "fma(x, y, z)", "x * y + z", "-x", "abs(x)", "min(x, y)", "max(x, y)", "clamp(x, -1.0f, 2.0f)", "saturate(x)",
        "floor(x)", "ceil(x)", "trunc(x)", "rint(x)", "round(x)", "fract(x)", "sign(x)", "step(x, y)", "mix(x, y, 0.25f)", "smoothstep(-2.0f, 3.0f, x)",
        "x < y ? z : 1.0f", "x == 0 ? 1.0f : 2.0f", "select(x, y, z > 0)", "copysign(x, y)", "dot(float3(x, y, z), float3(z, x, y))",
        "length(float3(x, y, z))", "distance(float2(x, y), float2(z, 1))", "cross(float3(x, y, z), float3(y, z, x)).y", "reflect(float3(x, y, z), float3(0, 1, 0)).y",
        "float(int(clamp(x, -1e6f, 1e6f)))", "float(uint(clamp(abs(x), 0.0f, 1e6f)))", "float(int(i) >> 8)", "float(i)", "float(int(i))", "fmod(clamp(x, -50.0f, 50.0f), 3.0f)",
        "ldexp(x, 3)", "normalize(float3(x, 1, z)).x", "float4x4(x, y, z, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 0, 1, 0)[2][1]",
        "(float3x3(x, y, z, 1, 2, 3, z, y, x) * float3(1, 2, 3)).z", "determinant(float2x2(x, y, z, 1))"});
    expressions("float-functions", true, 2e-5, {
        "sqrt(abs(x))", "rsqrt(abs(x) + 0.01f)", "sin(clamp(x, -100.0f, 100.0f))", "cos(clamp(x, -100.0f, 100.0f))", "tan(clamp(x, -1.4f, 1.4f))", "exp(clamp(x, -20.0f, 8.0f))", "exp2(clamp(x, -20.0f, 10.0f))",
        "exp10(clamp(x, -5.0f, 2.0f))", "log(abs(x) + 0.001f)", "log2(abs(x) + 0.001f)", "log10(abs(x) + 0.001f)", "pow(abs(clamp(x, -8.0f, 8.0f)) + 1e-3f, clamp(y, -3.0f, 3.0f))", "powr(abs(clamp(x, 0.1f, 8.0f)), 2.2f)",
        "asin(clamp(x, -1.0f, 1.0f))", "acos(clamp(x, -1.0f, 1.0f))", "atan(x)", "atan2(x, y + 0.5f)", "sinh(clamp(x, -4.0f, 4.0f))", "cosh(clamp(x, -4.0f, 4.0f))", "tanh(clamp(x, -20.0f, 20.0f))", "sincos(clamp(x, -9.0f, 9.0f), y)"});
    expressions("half", true, 2e-3, {
        "half(x) * half(y)", "half(x)", "float(half(i & 0x3ff))", "sqrt(abs(half(x)))", "clamp(half(x), 0.0h, 1.0h)", "max(half(x), half(y))", "float(half3(x, y, z).zxy.x)",
        "mix(half(clamp(x, -9.0f, 9.0f)), half(1), 0.5h)", "half(clamp(x, 0.0f, 9.0f)) < half(y) ? 1.0h : 2.0h"});
    expressions("int", false, 0, {
        "i + j", "i - j", "i * j", "i / max(j, 1u)", "i % max(j, 1u)", "uint(int(i) / max(int(j & 0xffff), 1))", "uint(int(i) % max(int(j & 0xffff), 1))", "i & j", "i | j", "i ^ j", "~i", "i << (j & 31)", "i >> (j & 31)",
        "uint(int(i) >> (j & 31))", "min(i, j)", "max(i, j)", "uint(min(int(i), int(j)))", "uint(max(int(i), int(j)))", "uint(abs(int(i)))", "absdiff(i, j)", "addsat(i, j)", "subsat(i, j)", "uint(addsat(int(i), int(j)))", "uint(subsat(int(i), int(j)))",
        "mulhi(i, j)", "uint(mulhi(int(i), int(j)))", "clz(i)", "ctz(i)", "popcount(i)", "reverse_bits(i)", "rotate(i, j & 31)", "extract_bits(i, j & 15, 1 + (n & 15))", "uint(extract_bits(int(i), j & 15, 1 + (n & 15)))", "insert_bits(i, j, n & 15, 1 + (i & 15))",
        "i < j", "int(i) < int(j)", "i == j ? n : i", "uint(as_type<int>(i) < 0)", "uint(float(i & 0xffffff))", "as_type<uint>(as_type<float>(i & 0x7f7fffff) + 0.0f) != 0xffffffff", "median3(i, j, n)"});
    expressions("small-int", false, 0, {
        "uint(uchar(i) + uchar(j))", "uint(uchar(uchar(i) + uchar(j)))", "uint(int(char(i)))", "uint(ushort(i) * ushort(j))", "uint(ushort(ushort(i) * ushort(j)))", "uint(int(short(i) >> (j & 15)))", "uint(ushort(i) >> (j & 15))",
        "as_type<uint>(uchar4(i, j, n, i >> 8))", "as_type<uint>(ushort2(i, j))", "uint(as_type<uchar4>(i).z)", "uint(int(as_type<char4>(i).w))", "uint(as_type<ushort2>(i).y)", "uint(clz(ushort(i)))", "uint(clz(uchar(i)))", "uint(popcount(ushort(i)))",
        "uint(addsat(uchar(i), uchar(j)))", "uint(int(subsat(char(i), char(j))))", "uint(max(short(i), short(j)))", "uint(abs(short(i)))", "uint(uchar(i) / max(uchar(j), uchar(1)))", "uint(int(short(i) / max(short(j & 0xff), short(1))))", "uint(reverse_bits(ushort(i)))", "uint(reverse_bits(uchar(i)))", "uint(ctz(ushort(i)))", "uint(ctz(uchar(i & 0xf0)))", "uint(popcount(uchar(i)))", "uint(extract_bits(ushort(i), j & 7, 1 + (n & 7)))", "uint(int(extract_bits(short(i), j & 7, 1 + (n & 7))))", "uint(insert_bits(ushort(i), ushort(j), n & 7, 1 + (i & 7)))"});
    expressions("long", false, 0, {
        "uint((ulong(i) * ulong(j)) >> 32)", "uint((ulong(i) << 32 | j) >> (n & 63))", "uint(((ulong(i) << 32 | j) << (n & 63)) >> 32)", "uint((long(ulong(i) << 32 | j) >> (n & 63)) >> 32)", "uint((ulong(i) + ulong(j)) >> 32)", "uint((ulong(i) - ulong(j)) >> 32)",
        "uint((ulong(i) << 32 | j) / max(ulong(n), 1ul))", "uint((ulong(i) << 32 | j) % max(ulong(n), 1ul))", "uint((ulong(i) << 32 | j) < (ulong(i) << 32 | n))", "uint(long(int(i)) >> 32)", "uint(clz(ulong(i & 0xff) << 32 | j))", "uint(popcount(ulong(i) << 32 | j))", "uint(reverse_bits(ulong(i) << 32 | j) >> 32)", "uint(reverse_bits(ulong(i) << 32 | j))", "uint(min(ulong(i) << 1, ulong(j)))"});
    expressions("packing", false, 0, {
        "pack_float_to_unorm4x8(saturate(float4(x, y, z, 0.5f)))", "pack_float_to_snorm4x8(clamp(float4(x, y, z, 0.5f), -1.0f, 1.0f))", "pack_half_to_unorm4x8(half4(0, 1, 0.5h, 0.25h))",
        "pack_float_to_unorm2x16(saturate(float2(x, y)))", "pack_float_to_snorm2x16(clamp(float2(x, y), -1.0f, 1.0f))", "uint(pack_float_to_unorm565(saturate(float3(x, y, z))))"});
    expressions("unpacking", true, 1e-6, {
        "unpack_unorm4x8_to_float(i).y", "unpack_snorm4x8_to_float(i).z", "unpack_unorm2x16_to_float(i).x", "unpack_snorm2x16_to_float(i).y"});
    expressions("srgb", true, 5e-4, {   // (Apple's curve is a fit)
        "unpack_unorm4x8_srgb_to_float(i).x", "unpack_unorm4x8_srgb_to_float(i).w", "unpack_unorm4x8_srgb_to_half(i).y",
        "float(pack_float_to_srgb_unorm4x8(saturate(float4(x, y, z, 0.5f))) & 0xff) / 2550", "float(pack_half_to_srgb_unorm4x8(half4(0, 0.5h, 0.1h, 0.25h)) >> 24) / 255"});
    expressions("conversions", false, 0, {
        "uint(x)", "uint(int(x))", "uint(uchar(clamp(x, 0.0f, 255.0f)))", "uint(int(short(clamp(x, -30000.0f, 30000.0f))))", "uint(x > y)", "uint(isnan(x))", "uint(isinf(x / y))", "uint(all(float3(x, y, z) > 0))", "uint(any(float3(x, y, z) > 5))", "uint(x == y || z < 0)", "uint(!(x < y))", "uint(x != y && y >= z)",
        "as_type<uint>(x)", "uint(as_type<ushort>(half(clamp(rint(x), -100.0f, 100.0f))))", "uint(signbit(x))"});
}

// a kernel over one buffer of words in and one out, N words a thread
// (IN_THREADS: GROUPS counts threads, the last group along an axis partial)
void program(const char* name, const std::string& source, uint32_t words, const unsigned (&groups)[3], const unsigned (&local)[3], double tolerance = -1, bool inThreads = false) {
    if (!wanted(name)) return;
    const Kernel k = kernel(source, name);
    if (k.ours == nullptr) return;
    Both in(gInts.data(), gInts.size() * 4), out(nullptr, words * 4);
    id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:k.metal];
    [e setBuffer:in.metal offset:0 atIndex:0], [e setBuffer:out.metal offset:0 atIndex:1];
    const MTLSize all = MTLSizeMake(groups[0], groups[1], groups[2]), size = MTLSizeMake(local[0], local[1], local[2]);
    if (inThreads) [e dispatchThreads:all threadsPerThreadgroup:size];
    else [e dispatchThreadgroups:all threadsPerThreadgroup:size];
    [e endEncoding], [cb commit], [cb waitUntilCompleted];
    arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
    arcturus_engine_buffer* buffers[2] = {in.ours, out.ours};
    const uint64_t offsets[2] = {0, 0};
    const uint64_t threads[3] = {groups[0], groups[1], groups[2]}, each[3] = {local[0], local[1], local[2]};
    if ((inThreads ? arcturus_engine_cb_dispatch_threads(mine, k.ours, threads, each, buffers, offsets, 2, nullptr, 0, nullptr, 0)
                   : arcturus_engine_cb_dispatch(mine, k.ours, groups, local, buffers, offsets, 2)) != 0) return refused(name, "dispatch");
    arcturus_engine_cb_commit(mine, nullptr, nullptr);
    arcturus_engine_cb_wait(mine);
    size_t wrong = 0;
    std::string first;
    for (uint32_t i = 0; i < words; i++) {
        const uint32_t a = out.a<uint32_t>()[i], b = out.b<uint32_t>()[i];
        if (errorOf(a, b, tolerance >= 0) <= std::max(tolerance, 0.0)) continue;
        if (wrong++ == 0) first = "[" + std::to_string(i) + "] Metal " + std::to_string(a) + " (" + std::to_string(asFloat(a)) + "), here " + std::to_string(b) + " (" + std::to_string(asFloat(b)) + ")";
    }
    result(name, wrong, words, first);
}

void programs() {
#define K "kernel void k(device const uint *w [[buffer(0)]], device uint *o [[buffer(1)]], uint t [[thread_position_in_grid]]"
    program("loops", K ") { uint n = w[t] % 100, a = 0, b = 1; for (uint i = 0; i < n; i++) { if (i % 7 == 3) continue; if (b > 1000000) break; uint c = a + b; a = b; b = c; } o[t] = a; }", 4096, {64, 1, 1}, {64, 1, 1});
    program("nested-loops", K ") { uint s = 0; for (uint i = 0; i < w[t] % 9; i++) { for (uint j = 0; j < w[t + i] % 5; j++) { if ((i ^ j) == 3) break; s += i * j + 1; } if (s > 40) { s ^= 0x80; continue; } s += 2; } o[t] = s; }", 4096, {64, 1, 1}, {64, 1, 1});
    program("switch", K ") { uint v = 0; switch (w[t] % 11) { case 0: v = 5; break; case 1: v = 7; case 2: v += 3; break; case 7: v = w[t + 1]; break; case 9: return; default: v = 1; } o[t] = v; }", 4096, {64, 1, 1}, {64, 1, 1});
    program("private-array", K ") { uint a[16]; for (uint i = 0; i < 16; i++) a[i] = w[t + i]; for (uint i = 0; i < 16; i++) for (uint j = 0; j + 1 < 16 - i; j++) if (a[j] > a[j + 1]) { uint x = a[j]; a[j] = a[j + 1]; a[j + 1] = x; } for (uint i = 0; i < 16; i++) o[t * 16 + i] = a[i]; }", 65536, {64, 1, 1}, {64, 1, 1});
    program("constant-table", "constant uint table[8] = {3, 1, 4, 1, 5, 9, 2, 6}; " K ") { o[t] = table[w[t] & 7] * table[(w[t] >> 5) & 7]; }", 4096, {64, 1, 1}, {64, 1, 1});
    program("threadgroup-memory", K ", uint l [[thread_index_in_threadgroup]], threadgroup uint *unused [[threadgroup(0)]]) { o[t] = l; }", 0, {1, 1, 1}, {64, 1, 1});
    program("barrier", K ", uint l [[thread_index_in_threadgroup]]) { threadgroup uint g[64]; g[l] = w[t]; threadgroup_barrier(mem_flags::mem_threadgroup); uint s = 0; for (uint i = 0; i <= l; i++) s += g[i]; threadgroup_barrier(mem_flags::mem_threadgroup); g[l] = s; threadgroup_barrier(mem_flags::mem_threadgroup); o[t] = g[63 - l]; }", 4096, {64, 1, 1}, {64, 1, 1});
    program("histogram", "kernel void k(device const uint *w [[buffer(0)]], device atomic_uint *o [[buffer(1)]], uint t [[thread_position_in_grid]]) { atomic_fetch_add_explicit(&o[w[t] & 63], 1, memory_order_relaxed); atomic_fetch_max_explicit(&o[64 + (w[t] & 15)], w[t], memory_order_relaxed); atomic_fetch_or_explicit(&o[80], w[t], memory_order_relaxed); atomic_fetch_xor_explicit(&o[81], w[t], memory_order_relaxed); atomic_fetch_min_explicit(&o[82], w[t], memory_order_relaxed); }", 84, {64, 1, 1}, {64, 1, 1});
    program("group-positions", "kernel void k(device const uint *w [[buffer(0)]], device uint *o [[buffer(1)]], uint3 g [[threadgroup_position_in_grid]], uint3 l [[thread_position_in_threadgroup]], uint3 t [[thread_position_in_grid]], uint3 s [[threads_per_threadgroup]], uint3 n [[threadgroups_per_grid]], uint li [[thread_index_in_threadgroup]], uint3 all [[threads_per_grid]]) { uint at = (t.z * all.y + t.y) * all.x + t.x; o[at] = g.x + g.y * 10 + g.z * 100 + l.x * 1000 + l.y * 10000 + l.z * 100000 + li * 1000000 + s.x + n.y; }", 5 * 4 * 3 * 4 * 3 * 2, {5, 4, 3}, {4, 3, 2});
    program("bytes", "kernel void k(device const uchar *w [[buffer(0)]], device uchar *o [[buffer(1)]], uint t [[thread_position_in_grid]]) { o[t * 4] = w[t * 3 + 1]; o[t * 4 + 1] = w[t] + 1; *(device ushort *)&o[t * 4 + 2] = *(device const ushort *)&w[t * 2]; }", 4096, {64, 1, 1}, {64, 1, 1});
    // (a copy of 14 bytes, and of 5: structures that begin at any multiple of 2, or anywhere)
    program("short-structs", "struct S { packed_half3 a; packed_ushort3 b; half c; }; struct B { uchar b[5]; }; kernel void k(device const uint *w [[buffer(0)]], device uchar *o [[buffer(1)]], uint t [[thread_position_in_grid]]) { device const S *s = (device const S *)w; device S *d = (device S *)o; d[t] = s[t ^ 1]; ((device B *)(o + 7168))[t] = ((device const B *)w)[t ^ 3]; }", 2432, {8, 1, 1}, {64, 1, 1});
    program("structs", "struct S { packed_float3 a; uchar2 b; ushort c; float4 d; half2 h; uint e; }; kernel void k(device const uint *w [[buffer(0)]], device S *o [[buffer(1)]], uint t [[thread_position_in_grid]]) { S s; s.a = packed_float3(w[t] & 255, 1, 2); s.b = uchar2(w[t], 7); s.c = w[t] >> 16; s.d = float4(1, 2, 3, w[t] & 3); s.h = half2(1.5h, w[t] & 7); s.e = t; o[t] = s; o[t].d.y = 9; o[t].a[1] = 4; }", 1024 * 12, {16, 1, 1}, {64, 1, 1});
    program("pointers", K ") { device const uint *p = (w[t] & 1) ? w + t : w + 2 * t; uint s = 0; for (uint i = 0; i < 4; i++, p += 1 + (w[t] >> 30)) s = s * 31 + *p; o[t] = s; }", 2048, {32, 1, 1}, {64, 1, 1});
    program("functions", "static uint f(uint n); static uint f(uint n) { uint r = 1; while (n > 1) { r *= n; n -= 1; } return r; } static void g(thread uint &a, threadgroup uint &b) { a += b; } " K ", uint l [[thread_index_in_threadgroup]]) { threadgroup uint x; if (l == 0) x = 5; threadgroup_barrier(mem_flags::mem_threadgroup); uint v = f(w[t] % 8); g(v, x); o[t] = v; }", 2048, {32, 1, 1}, {64, 1, 1});
    program("simd", K ", uint l [[thread_index_in_threadgroup]], uint s [[thread_index_in_simdgroup]], uint width [[threads_per_simdgroup]]) { threadgroup atomic_uint total; if (l == 0) atomic_store_explicit(&total, 0, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); if (simd_is_first()) atomic_fetch_add_explicit(&total, simd_sum(w[t]) * 0 + width, memory_order_relaxed); else (void)simd_sum(w[t]); threadgroup_barrier(mem_flags::mem_threadgroup); o[t] = (s < width) + atomic_load_explicit(&total, memory_order_relaxed); }", 2048, {32, 1, 1}, {64, 1, 1});
    program("simd-sums", K ") { uint v = w[t] & 0xffff; o[t * 8] = simd_sum(v); o[t * 8 + 1] = simd_max(v); o[t * 8 + 2] = simd_min(v); o[t * 8 + 3] = simd_prefix_exclusive_sum(v); o[t * 8 + 4] = simd_broadcast(v, 5); o[t * 8 + 5] = simd_shuffle_xor(v, 3); o[t * 8 + 6] = simd_any(v > 0xfff0); }", 2048 * 8, {32, 1, 1}, {64, 1, 1});
    program("quads", K ") { uint v = w[t] & 0xffff; o[t * 4 + 1] = quad_broadcast(v, 2); o[t * 4 + 2] = quad_shuffle_xor(v, 1); }", 2048 * 4, {32, 1, 1}, {64, 1, 1});
    program("divergent-barrier-loop", K ", uint l [[thread_index_in_threadgroup]]) { threadgroup uint g[64]; uint v = w[t]; for (uint r = 0; r < 6; r++) { g[l] = v; threadgroup_barrier(mem_flags::mem_threadgroup); v = v * 17 + g[(l + (1u << r)) & 63]; threadgroup_barrier(mem_flags::mem_threadgroup); } o[t] = v; }", 2048, {32, 1, 1}, {64, 1, 1});
#undef K
    // grids counted in threads: everything a kernel can ask about where it is, in whole groups, one short group and every
    // way of having partial ones; and a sum over a group's memory, which has a partial group's threads and no others
    const std::string places = "kernel void k(device const uint *w [[buffer(0)]], device uint *o [[buffer(1)]], uint3 g [[threadgroup_position_in_grid]], uint3 l [[thread_position_in_threadgroup]], uint3 t [[thread_position_in_grid]], uint3 s [[threads_per_threadgroup]], uint3 n [[threadgroups_per_grid]], uint li [[thread_index_in_threadgroup]], uint3 all [[threads_per_grid]], uint3 d [[dispatch_threads_per_threadgroup]]) { threadgroup atomic_uint sum; if (li == 0) atomic_store_explicit(&sum, 0, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); device uint *p = o + ((t.z * all.y + t.y) * all.x + t.x) * 24; atomic_fetch_add_explicit(&sum, w[(t.z * 31 + t.y * 7 + t.x) & 1023] & 0xffff, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); uint3 v[7] = {g, l, t, s, n, all, d}; for (uint i = 0; i < 7; i++) for (uint a = 0; a < 3; a++) p[i * 3 + a] = v[i][a]; p[21] = li; p[22] = atomic_load_explicit(&sum, memory_order_relaxed); p[23] = w[t.x]; }";
    const unsigned grids[][2][3] = {{{16, 8, 4}, {8, 4, 2}}, {{5, 3, 1}, {8, 8, 1}}, {{33, 1, 1}, {32, 1, 1}}, {{19, 8, 2}, {8, 4, 2}}, {{16, 7, 1}, {8, 4, 1}}, {{8, 4, 5}, {8, 4, 2}}, {{13, 11, 7}, {4, 4, 4}}, {{3, 9, 1}, {8, 4, 1}}};
    for (const auto& x : grids) {
        program(("grid-in-threads-" + std::to_string(x[0][0]) + "x" + std::to_string(x[0][1]) + "x" + std::to_string(x[0][2])).c_str(), places, x[0][0] * x[0][1] * x[0][2] * 24, x[0], x[1], -1, true);
    }
}

// --- textures: the same texels on both sides, read at the same places -------------------------------------------------------

struct Format {
    const char* name;
    MTLPixelFormat format;
    uint32_t bytes;
    enum Kind { kUnorm, kFloat16, kFloat32, kUint, kSint, kPacked } kind;
};
const Format kFormats[] = {
    {"RGBA8Unorm", MTLPixelFormatRGBA8Unorm, 4, Format::kUnorm}, {"BGRA8Unorm", MTLPixelFormatBGRA8Unorm, 4, Format::kUnorm},
    {"RGBA8Unorm_sRGB", MTLPixelFormatRGBA8Unorm_sRGB, 4, Format::kUnorm}, {"BGRA8Unorm_sRGB", MTLPixelFormatBGRA8Unorm_sRGB, 4, Format::kUnorm},
    {"RGBA8Snorm", MTLPixelFormatRGBA8Snorm, 4, Format::kUnorm}, {"R8Unorm", MTLPixelFormatR8Unorm, 1, Format::kUnorm}, {"A8Unorm", MTLPixelFormatA8Unorm, 1, Format::kUnorm},
    {"RG8Unorm", MTLPixelFormatRG8Unorm, 2, Format::kUnorm}, {"R16Unorm", MTLPixelFormatR16Unorm, 2, Format::kUnorm}, {"RG16Unorm", MTLPixelFormatRG16Unorm, 4, Format::kUnorm},
    {"RGBA16Unorm", MTLPixelFormatRGBA16Unorm, 8, Format::kUnorm}, {"R16Float", MTLPixelFormatR16Float, 2, Format::kFloat16}, {"RG16Float", MTLPixelFormatRG16Float, 4, Format::kFloat16},
    {"RGBA16Float", MTLPixelFormatRGBA16Float, 8, Format::kFloat16}, {"R32Float", MTLPixelFormatR32Float, 4, Format::kFloat32}, {"RG32Float", MTLPixelFormatRG32Float, 8, Format::kFloat32},
    {"RGBA32Float", MTLPixelFormatRGBA32Float, 16, Format::kFloat32}, {"RGB10A2Unorm", MTLPixelFormatRGB10A2Unorm, 4, Format::kPacked}, {"BGR10A2Unorm", MTLPixelFormatBGR10A2Unorm, 4, Format::kPacked},
    {"RG11B10Float", MTLPixelFormatRG11B10Float, 4, Format::kPacked}, {"RGB9E5Float", MTLPixelFormatRGB9E5Float, 4, Format::kPacked}, {"B5G6R5Unorm", MTLPixelFormatB5G6R5Unorm, 2, Format::kPacked},
    {"BGR5A1Unorm", MTLPixelFormatBGR5A1Unorm, 2, Format::kPacked}, {"BGR10_XR", MTLPixelFormatBGR10_XR, 4, Format::kPacked}, {"BGR10_XR_sRGB", MTLPixelFormatBGR10_XR_sRGB, 4, Format::kPacked},
    {"BGRA10_XR", MTLPixelFormatBGRA10_XR, 8, Format::kPacked}, {"R8Uint", MTLPixelFormatR8Uint, 1, Format::kUint}, {"RGBA8Uint", MTLPixelFormatRGBA8Uint, 4, Format::kUint},
    {"RGBA16Uint", MTLPixelFormatRGBA16Uint, 8, Format::kUint}, {"R32Uint", MTLPixelFormatR32Uint, 4, Format::kUint}, {"RGBA32Uint", MTLPixelFormatRGBA32Uint, 16, Format::kUint},
    {"RGBA8Sint", MTLPixelFormatRGBA8Sint, 4, Format::kSint}, {"R16Sint", MTLPixelFormatR16Sint, 2, Format::kSint}, {"RG32Sint", MTLPixelFormatRG32Sint, 8, Format::kSint},
};
const Format& formatNamed(const char* name) {
    for (const Format& f : kFormats) if (strcmp(f.name, name) == 0) return f;
    std::abort();
}
uint16_t halfOf(float f) {   // (of the plain sizes used here)
    const uint32_t u = as_bits(f);
    const int e = int(u >> 23 & 0xff) - 112;
    return uint16_t((u >> 16 & 0x8000) | (e <= 0 ? 0 : uint32_t(e) << 10 | (u >> 13 & 0x3ff)));
}
std::vector<uint8_t> texels(const Format& f, size_t count, std::mt19937& rng) {
    std::vector<uint8_t> v(count * f.bytes);
    for (uint8_t& b : v) b = uint8_t(rng());
    if (f.kind == Format::kFloat32) for (size_t i = 0; i < v.size() / 4; i++) reinterpret_cast<float*>(v.data())[i] = float(rng() % 4001) / 1000 - 2;
    if (f.kind == Format::kFloat16) for (size_t i = 0; i < v.size() / 2; i++) reinterpret_cast<uint16_t*>(v.data())[i] = halfOf(float(rng() % 4001) / 1000 - 2);
    if (f.format == MTLPixelFormatRG11B10Float) for (size_t i = 0; i < count; i++) reinterpret_cast<uint32_t*>(v.data())[i] &= 0x783df7bf & 0x7bdef7bf;   // (no infinities)
    if (f.format == MTLPixelFormatRGB9E5Float) for (size_t i = 0; i < count; i++) reinterpret_cast<uint32_t*>(v.data())[i] = (uint32_t(rng()) & 0x7ffffff) | (12 + uint32_t(rng() % 6)) << 27;
    if (f.format == MTLPixelFormatBGRA10_XR) for (size_t i = 0; i < count * 4; i++) reinterpret_cast<uint16_t*>(v.data())[i] &= 0xffc0;
    if (f.format == MTLPixelFormatBGR10_XR || f.format == MTLPixelFormatBGR10_XR_sRGB) for (size_t i = 0; i < count; i++) reinterpret_cast<uint32_t*>(v.data())[i] &= 0x3fffffff;
    return v;
}

struct Image {
    id<MTLTexture> metal = nil;
    arcturus_engine_texture* ours = nullptr;
};
// TYPE as MTLTextureType numbers it; LAYERS slices (a cube's faces), or a 3D texture's DEPTH in the same place
Image image(const Format& f, MTLTextureType type, uint32_t w, uint32_t h, uint32_t layers, uint32_t levels, std::mt19937& rng, bool store = false, uint32_t samples = 1, bool target = false) {
    Image x;
    MTLTextureDescriptor* d = [MTLTextureDescriptor new];
    d.textureType = type, d.pixelFormat = f.format, d.width = w, d.height = h, d.mipmapLevelCount = levels, d.sampleCount = samples;
    const bool deep = type == MTLTextureType3D, cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    if (deep) d.depth = layers;
    else d.arrayLength = cube ? layers / 6 : layers;
    d.usage = MTLTextureUsageShaderRead | (store ? MTLTextureUsageShaderWrite : 0) | (target ? MTLTextureUsageRenderTarget : 0);
    d.storageMode = samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    x.metal = [gMetal newTextureWithDescriptor:d];
    const unsigned usage = unsigned(d.usage);
    if (samples > 1) x.ours = arcturus_engine_texture_new_multisample(gDevice, unsigned(f.format), w, h, samples, usage);
    else if (deep) x.ours = arcturus_engine_texture_new_3d(gDevice, unsigned(f.format), w, h, layers, usage);
    else if (layers > 1) x.ours = arcturus_engine_texture_new_layered(gDevice, unsigned(type), unsigned(f.format), w, h, layers, levels, usage);
    else x.ours = arcturus_engine_texture_new_levels(gDevice, unsigned(type), unsigned(f.format), w, h, levels, usage);
    if (x.ours == nullptr || samples > 1) return x;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = std::max(1u, w >> l), lh = std::max(1u, h >> l), row = lw * f.bytes;
        for (uint32_t z = 0; z < layers; z++) {
            const std::vector<uint8_t> v = texels(f, size_t(lw) * lh, rng);
            const bool flat = type == MTLTextureType1D || type == MTLTextureType1DArray;
            [x.metal replaceRegion:deep ? MTLRegionMake3D(0, 0, z, lw, lh, 1) : flat ? MTLRegionMake1D(0, lw) : MTLRegionMake2D(0, 0, lw, lh) mipmapLevel:l slice:deep ? 0 : z withBytes:v.data()
                       bytesPerRow:flat ? 0 : row bytesPerImage:deep ? row * lh : 0];
            const int ok = layers > 1 ? arcturus_engine_texture_replace_3d(x.ours, l, 0, 0, z, lw, lh, 1, v.data(), row, row * lh)
                                      : arcturus_engine_texture_replace_level(x.ours, l, 0, 0, lw, lh, v.data(), row);
            if (ok != 0) std::printf("       replace: %s\n", arcturus_engine_error());
        }
    }
    return x;
}

// a kernel of one texture and one sampler: WORDS results a thread from three floats and three words
void reads(const char* name, const std::string& source, const Image& t, MTLSamplerDescriptor* sd, uint32_t words, double tolerance, double share = 0) {
    if (!wanted(name)) return;
    if (t.metal == nil || t.ours == nullptr) return refused(name, "texture");
    const Kernel k = kernel(source, name);
    if (k.ours == nullptr) return;
    constexpr uint32_t threads = 2048;
    Both f(gFloats.data(), gFloats.size() * 4), w(gInts.data(), gInts.size() * 4), o(nullptr, threads * words * 4);
    id<MTLSamplerState> ms = [gMetal newSamplerStateWithDescriptor:sd];
    arcturus_engine_sampler_desc od{};
    od.min_filter = unsigned(sd.minFilter), od.mag_filter = unsigned(sd.magFilter), od.mip_filter = unsigned(sd.mipFilter);
    od.s_address = unsigned(sd.sAddressMode), od.t_address = unsigned(sd.tAddressMode), od.r_address = unsigned(sd.rAddressMode);
    od.normalized_coordinates = sd.normalizedCoordinates, od.lod_min_clamp = sd.lodMinClamp, od.lod_max_clamp = sd.lodMaxClamp;
    od.max_anisotropy = unsigned(sd.maxAnisotropy), od.compare_function = unsigned(sd.compareFunction), od.border_color = unsigned(sd.borderColor);
    arcturus_engine_sampler* os = arcturus_engine_sampler_new(gDevice, &od);
    if (os == nullptr) return refused(name, "sampler");
    id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:k.metal];
    [e setBuffer:f.metal offset:0 atIndex:0], [e setBuffer:w.metal offset:0 atIndex:1], [e setBuffer:o.metal offset:0 atIndex:2];
    [e setTexture:t.metal atIndex:0], [e setSamplerState:ms atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake(threads / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding], [cb commit], [cb waitUntilCompleted];
    arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
    const unsigned groups[3] = {threads / 64, 1, 1}, local[3] = {64, 1, 1};
    arcturus_engine_buffer* buffers[3] = {f.ours, w.ours, o.ours};
    const uint64_t offsets[3] = {0, 0, 0};
    arcturus_engine_texture* textures[1] = {t.ours};
    arcturus_engine_sampler* samplers[1] = {os};
    if (arcturus_engine_cb_dispatch2(mine, k.ours, groups, local, buffers, offsets, 3, textures, 1, samplers, 1) != 0) return refused(name, "dispatch");
    arcturus_engine_cb_commit(mine, nullptr, nullptr);
    arcturus_engine_cb_wait(mine);
    size_t wrong = 0;
    std::string first;
    for (uint32_t i = 0; i < threads * words; i++) {
        const uint32_t a = o.a<uint32_t>()[i], b = o.b<uint32_t>()[i];
        if (errorOf(a, b, tolerance > 0) <= tolerance) continue;
        const uint32_t n = i / words * 3;
        if (wrong++ < 3) {
            char text[300];
            snprintf(text, sizeof text, "\n         [%u] x %g y %g z %g i %#x: Metal %.6g (%#x), here %.6g (%#x)", i % words, gFloats[n], gFloats[n + 1], gFloats[n + 2], gInts[n], asFloat(a), a, asFloat(b), b);
            first += text;
        }
    }
    if (double(wrong) <= share * threads * words) wrong = 0;
    result(name, wrong, threads * words, first);
}

const std::string kReads = "(device const float *f [[buffer(0)]], device const uint *w [[buffer(1)]], device float4 *o [[buffer(2)]], uint i [[thread_position_in_grid]], sampler s [[sampler(0)]], ";
const std::string kPlace = ") {\n  float x = f[i * 3], y = f[i * 3 + 1], z = f[i * 3 + 2]; uint a = w[i * 3], b = w[i * 3 + 1], c = w[i * 3 + 2]; (void)x; (void)y; (void)z; (void)a; (void)b; (void)c;\n  o[i] = ";

void textures() {
    std::mt19937 rng(77);
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    for (const Format& f : kFormats) {   // every format's texels as they are
        // (one the engine does not serve, and those it keeps as BGRA8 and RGBA16Float: texture.hpp)
        if (f.format == MTLPixelFormatRGB9E5Float || f.format == MTLPixelFormatBGR10_XR || f.format == MTLPixelFormatBGR10_XR_sRGB || f.format == MTLPixelFormatBGRA10_XR) continue;
        const char* type = f.kind == Format::kUint ? "uint" : f.kind == Format::kSint ? "int" : "float";
        const Image t = image(f, MTLTextureType2D, 33, 17, 1, 1, rng);
        reads((std::string("read-") + f.name).c_str(), "kernel void k" + kReads + "texture2d<" + type + "> t [[texture(0)]]" + kPlace + "as_type<float4>(t.read(uint2(a % 33, b % 17)));}", t, s, 4,
              f.kind == Format::kUint || f.kind == Format::kSint ? 0 : 6e-4);
    }
    const MTLSamplerAddressMode modes[] = {MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeMirrorClampToEdge, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToBorderColor};
    const Image t = image(formatNamed("RGBA8Unorm"), MTLTextureType2D, 16, 11, 1, 1, rng);
    for (uint32_t m = 0; m < 6; m++) {
        for (uint32_t linear = 0; linear < 2; linear++) {
            s = [MTLSamplerDescriptor new];
            s.sAddressMode = modes[m], s.tAddressMode = modes[(m + 2) % 6];
            s.minFilter = s.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            if (m == 5 || m == 3) s.borderColor = MTLSamplerBorderColorOpaqueWhite;
            // (a GPU's weights have 8 bits; a nearest place right between two texels may go either way)
            reads(("address-" + std::to_string(m) + (linear ? "-linear" : "-nearest")).c_str(), "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y) * 0.4f);}", t, s, 4, linear ? 0.012 : 1e-3, 0.002);
        }
    }
    s = [MTLSamplerDescriptor new];
    s.normalizedCoordinates = NO, s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    reads("pixel-coordinates", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y));}", t, s, 4, 0.012, 0.002);
    const Image mips = image(formatNamed("RGBA8Unorm"), MTLTextureType2D, 64, 32, 1, 7, rng);
    for (uint32_t mip = 0; mip < 3; mip++) {
        s = [MTLSamplerDescriptor new];
        s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear, s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeRepeat;
        s.mipFilter = MTLSamplerMipFilter(mip);
        const std::string n = std::to_string(mip);
        reads(("level-" + n).c_str(), "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y), level(abs(z)));}", mips, s, 4, 0.02, 0.01);
        reads(("gradient-" + n).c_str(), "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y), gradient2d(float2(z * 0.02f, 0), float2(0, 0.01f)));}", mips, s, 4, 0.03, 0.01);
    }
    s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear, s.mipFilter = MTLSamplerMipFilterLinear, s.lodMinClamp = 1.25f, s.lodMaxClamp = 2.5f;
    reads("level-clamped", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y) * 0.1f, level(abs(z)));}", mips, s, 4, 0.02, 0.004);
    reads("level-read", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.read(uint2(a, b) % uint2(64 >> (c % 5), 32 >> (c % 5)), c % 5);}", mips, s, 4, 1e-3);
    reads("sizes", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "float4(t.get_width(a % 7), t.get_height(a % 7), t.get_num_mip_levels(), 1);}", mips, s, 4, 1e-6);
    s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    reads("offset", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y) * 0.1f, int2(3, -2));}", t, s, 4, 0.012, 0.002);
    reads("gather", "kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.gather(s, float2(x, y) * 0.1f, int2(0), component::y);}", t, s, 4, 1e-3, 0.004);
    const Image a = image(formatNamed("BGRA8Unorm"), MTLTextureType2DArray, 12, 9, 5, 3, rng), c = image(formatNamed("RGBA16Float"), MTLTextureTypeCube, 16, 16, 6, 1, rng),
                ca = image(formatNamed("RGBA8Unorm"), MTLTextureTypeCubeArray, 8, 8, 12, 1, rng), v = image(formatNamed("RGBA8Unorm"), MTLTextureType3D, 9, 7, 5, 1, rng),
                o1 = image(formatNamed("RGBA8Unorm"), MTLTextureType1D, 40, 1, 1, 1, rng);
    reads("array", "kernel void k" + kReads + "texture2d_array<float> t [[texture(0)]]" + kPlace + "t.sample(s, float2(x, y) * 0.1f, a % 6);}", a, s, 4, 0.012, 0.002);
    reads("array-size", "kernel void k" + kReads + "texture2d_array<float> t [[texture(0)]]" + kPlace + "float4(t.get_array_size(), t.get_width(), t.get_height(1), t.get_num_mip_levels());}", a, s, 4, 1e-6);
    reads("cube-nearest", "kernel void k" + kReads + "texturecube<float> t [[texture(0)]]" + kPlace + "t.sample(s, float3(x, y, z + 0.01f));}", c, [MTLSamplerDescriptor new], 4, 1e-3, 0.01);
    reads("cube-linear", "kernel void k" + kReads + "texturecube<float> t [[texture(0)]]" + kPlace + "t.sample(s, float3(x, y, z + 0.01f));}", c, s, 4, 0.05, 0.02);
    reads("cube-array", "kernel void k" + kReads + "texturecube_array<float> t [[texture(0)]]" + kPlace + "t.sample(s, float3(x, y, z + 0.01f), a & 1);}", ca, [MTLSamplerDescriptor new], 4, 1e-3, 0.01);
    reads("cube-array-size", "kernel void k" + kReads + "texturecube_array<float> t [[texture(0)]]" + kPlace + "float4(t.get_array_size(), t.get_width(), 0, 0);}", ca, s, 4, 1e-6);
    reads("volume-linear", "kernel void k" + kReads + "texture3d<float> t [[texture(0)]]" + kPlace + "t.sample(s, float3(x, y, z) * 0.1f);}", v, s, 4, 0.02, 0.002);
    reads("volume-read", "kernel void k" + kReads + "texture3d<float> t [[texture(0)]]" + kPlace + "t.read(uint3(a % 9, b % 7, c % 5));}", v, s, 4, 1e-3);
    reads("line", "kernel void k" + kReads + "texture1d<float> t [[texture(0)]]" + kPlace + "t.read(a % 40);}", o1, s, 4, 1e-3);
    reads("half-sample", "kernel void k" + kReads + "texture2d<half> t [[texture(0)]]" + kPlace + "float4(t.sample(s, float2(x, y) * 0.1f).bgra);}", t, s, 4, 0.012, 0.002);
    reads("constexpr-sampler", "constexpr sampler q(filter::linear, address::mirrored_repeat); kernel void k" + kReads + "texture2d<float> t [[texture(0)]]" + kPlace + "t.sample(q, float2(x, y) * 0.3f) + 0 * t.sample(s, float2(0));}", t, s, 4, 0.012, 0.002);
    reads("integer-sample", "kernel void k" + kReads + "texture2d<uint> t [[texture(0)]]" + kPlace + "as_type<float4>(t.sample(s, float2(x, y) * 0.1f));}", image(formatNamed("RGBA8Uint"), MTLTextureType2D, 16, 11, 1, 1, rng), [MTLSamplerDescriptor new], 4, 0, 0.004);
    // stores, seen through a read of the same texture in the next kernel
    for (const Format& f : kFormats) {
        const std::string name = std::string("store-") + f.name;
        if (!wanted(name.c_str()) || f.format == MTLPixelFormatRGBA8Unorm_sRGB || f.format == MTLPixelFormatBGRA8Unorm_sRGB || f.kind == Format::kPacked || f.format == MTLPixelFormatA8Unorm) continue;
        const char* type = f.kind == Format::kUint ? "uint" : f.kind == Format::kSint ? "int" : "float";
        const Image x = image(f, MTLTextureType2D, 64, 32, 1, 1, rng, true);
        if (x.metal == nil || x.ours == nullptr) { refused(name.c_str(), "texture"); continue; }
        const std::string head = std::string("kernel void k") + kReads + "texture2d<" + type + ", access::write> t [[texture(0)]]" + kPlace;
        const std::string value = f.kind == Format::kUint || f.kind == Format::kSint ? std::string(type) + "4(a, b, c, a ^ b)" : "float4(x * 0.1f, y * 0.1f, z, 0.5f)";
        reads((name + "-write").c_str(), head + "0; t.write(" + value + ", uint2(i % 64, i / 64)); (void)s; }", x, [MTLSamplerDescriptor new], 4, 0);
        reads((name + "-read").c_str(), std::string("kernel void k") + kReads + "texture2d<" + type + "> t [[texture(0)]]" + kPlace + "as_type<float4>(t.read(uint2(i % 64, i / 64)));}", x, [MTLSamplerDescriptor new], 4,
              f.kind == Format::kUint || f.kind == Format::kSint ? 0 : 5e-3);
    }
}

// --- draws: the same vertices into the same attachments ------------------------------------------------------------------------

struct Corner {
    float p[4], c[4], uv[2];
    uint32_t id, pad;
};
struct Scene {
    const char* name;
    std::string fragment;                        // the body of float4 f(In in, texture2d<float> t, sampler s, constant float4 &u)
    std::string before = "", returns = "float4", vertexMore = "";
    std::vector<const char*> color = {"BGRA8Unorm"};
    MTLPixelFormat depth = MTLPixelFormatInvalid;
    uint32_t samples = 1, triangles = 40, instances = 1;
    MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
    MTLCompareFunction compare = MTLCompareFunctionLess;
    int blend[6] = {-1, 0, 0, 0, 0, 0};          // rgb op, alpha op, the factors: source rgb, destination rgb, source alpha, destination alpha
    MTLCullMode cull = MTLCullModeNone;
    bool perspective = false, clipped = true, indexed = false, mips = false;
    double tolerance = 2.01, share = 0.0015;     // in steps of an 8-bit channel; the part of the pixels allowed past it (edges, where a GPU's own grid decides)
    uint32_t size = 240;
    int resolveDepth = -1;                       // an MTLMultisampleDepthResolveFilter: the depth resolved with it and compared too
    double depthTolerance = 1e-3;
    uint32_t stencil = 0;                        // not 0: a stencil test of each face, what it asks and does drawn from this seed
    float bias[3] = {0, 0, 0};                   // constant, slope, clamp
    bool clampDepth = false, outlined = false, turned = false;   // (TURNED: counterclockwise is the front)
    uint32_t scissor[4] = {0, 0, 0, 0};          // (no width: none set)
    double window[6] = {0, 0, 0, 0, 0, 1};       // the viewport: no width, the whole target
    bool wide = false, restarts = false, indirect = false;   // 32-bit indices; every ninth one that begins a strip anew; the counts in a buffer
    uint32_t from = 0;                           // the first vertex, or added to each index
    uint32_t fromInstance = 0, channels = 15;    // and the first instance; the write mask
    int counting = 0;                            // an MTLVisibilityResultMode: what is counted, compared
    uint32_t madeFor = 0;                        // not 0: the samples the pipeline says, other than the pass's
    uint32_t deep = 0;                           // not 0: the depth texture's own size, less than the colour's: what is drawn is that corner, and it alone compared
    MTLTextureType kind = MTLTextureType2D;      // another: it has six slices, and the fifth of them is drawn into
    uint32_t area[2] = {0, 0};                   // the render target the pass says it has, past which the pictures stay; whole tiles of an M1, which clears those
    bool copyDepth = false;                      // the depth drawn copied: a part of it into another texture, and that into a buffer
};

void draws(const Scene& x) {
    if (!wanted(x.name)) return;
    std::mt19937 rng(123);
    auto u = [&] { return float(rng() % 10001) / 10000.0f; };
    const std::string source =
        "struct Corner { packed_float4 p, c; packed_float2 uv; uint id, pad; };\n"
        "struct In { float4 position [[position]]; float4 color; float2 uv; float4 flat_ [[flat]]; float3 linear [[center_no_perspective]];" + std::string(x.primitive == MTLPrimitiveTypePoint ? " float size [[point_size]];" : "") + " };\n" + x.before +
        "\nvertex In v(device const Corner *c [[buffer(0)]], constant float4 &u [[buffer(1)]], uint i [[vertex_id]], uint n [[instance_id]]) {\n"
        "  In o; o.position = float4(c[i].p); o.color = float4(c[i].c); o.uv = float2(c[i].uv); o.flat_ = float4(c[i].c).wzyx; o.linear = float3(c[i].c.xyz);\n"
        "  o.position.xy += float2(n % 3, n / 3) * 0.3f * o.position.w;\n" + (x.primitive == MTLPrimitiveTypePoint ? "  o.size = 1 + c[i].id % 23;\n" : "") + x.vertexMore + "  return o; }\n"
        "struct Stage { float4 position [[position]]; float4 color; float2 uv; float4 flat_ [[flat]]; float3 linear [[center_no_perspective]]; };\n"
        "fragment " + x.returns + " f(Stage in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float4 &u [[buffer(0)]]" +
        (x.fragment.find("front") != std::string::npos ? ", bool front [[front_facing]]" : "") + (x.fragment.find("point") != std::string::npos ? ", float2 point [[point_coord]]" : "") +
        (x.fragment.find("there") != std::string::npos ? ", float4 there [[color(0)]]" : "") + (x.fragment.find("beside") != std::string::npos ? ", float4 beside [[color(1)]]" : "") + (x.fragment.find("sample_") != std::string::npos ? ", uint sample_ [[sample_id]]" : "") + ") { " + x.fragment + " }\n";
    id<MTLLibrary> l = library(source, x.name);
    if (l == nil) { gRan++; return; }
    id<MTLFunction> vf = [l newFunctionWithName:@"v"], ff = [l newFunctionWithName:@"f"];
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf, pd.fragmentFunction = ff, pd.rasterSampleCount = x.madeFor != 0 ? x.madeFor : x.samples, pd.depthAttachmentPixelFormat = x.depth;
    if (x.stencil != 0) pd.stencilAttachmentPixelFormat = x.depth;
    for (size_t k = 0; k < x.color.size(); k++) {
        pd.colorAttachments[k].pixelFormat = formatNamed(x.color[k]).format, pd.colorAttachments[k].writeMask = x.channels;
        if (x.blend[0] < 0) continue;
        MTLRenderPipelineColorAttachmentDescriptor* a = pd.colorAttachments[k];
        a.blendingEnabled = YES, a.rgbBlendOperation = MTLBlendOperation(x.blend[0]), a.alphaBlendOperation = MTLBlendOperation(x.blend[1]);
        a.sourceRGBBlendFactor = MTLBlendFactor(x.blend[2]), a.destinationRGBBlendFactor = MTLBlendFactor(x.blend[3]);
        a.sourceAlphaBlendFactor = MTLBlendFactor(x.blend[4]), a.destinationAlphaBlendFactor = MTLBlendFactor(x.blend[5]);
    }
    NSError* e = nil;
    id<MTLRenderPipelineState> mp = [gMetal newRenderPipelineStateWithDescriptor:pd error:&e];
    if (mp == nil) { std::printf("FAIL %s: %s\n", x.name, e.description.UTF8String); gRan++, gFailed++; return; }
    NSData *va = airOf(vf), *fa = airOf(ff);
    arcturus_engine_program* op = arcturus_engine_program_new_bitcode_samples(va.bytes, va.length, nullptr, 0, fa.bytes, fa.length, nullptr, 0, nullptr, 0, unsigned(formatNamed(x.color[0]).format), x.madeFor != 0 ? x.madeFor : x.samples);
    if (op == nullptr) return refused(x.name, "program");
    for (unsigned k = 0; k < x.color.size(); k++) {
        const bool on = x.blend[0] >= 0;
        arcturus_engine_program_set_blend_at(op, k, on, on ? unsigned(x.blend[0]) : 0, unsigned(x.blend[1]), unsigned(x.blend[2]), unsigned(x.blend[3]), unsigned(x.blend[4]), unsigned(x.blend[5]), x.channels);
    }
    std::vector<Corner> c;
    std::vector<uint16_t> index;
    for (uint32_t i = 0; i < x.triangles; i++) {
        const float cx = 2 * u() - 1, cy = 2 * u() - 1;
        for (uint32_t k = 0; k < 3; k++) {
            Corner v{};
            const float w = x.perspective ? 0.6f + 3 * u() : 1.0f;
            v.p[0] = (cx + 1.2f * u() - 0.6f) * w, v.p[1] = (cy + 1.2f * u() - 0.6f) * w, v.p[2] = u() * w, v.p[3] = w;
            if (x.perspective && x.clipped && i % 7 == 3 && k == 1) v.p[3] = -0.3f;       // (a corner behind the eye)
            if (x.perspective && x.clipped && i % 7 == 5 && k == 2) v.p[2] = -0.4f * w;   // (and one nearer than the near plane)
            for (float& f : v.c) f = u();
            v.uv[0] = 2 * u() - 0.5f, v.uv[1] = 2 * u() - 0.5f, v.id = uint32_t(rng());
            c.push_back(v);
            index.push_back(uint16_t(x.triangles * 3 - 1 - i * 3 - k));
        }
    }
    for (size_t i = 8; x.restarts && i < index.size(); i += 9) index[i] = 0xffff;
    for (uint16_t& i : index) i = i == 0xffff ? i : uint16_t(i % (x.triangles * 3 - (x.indexed ? x.from : 0)));
    std::vector<uint32_t> wide(index.begin(), index.end());
    for (uint32_t& i : wide) i = i == 0xffff ? ~0u : i;
    Both vb(c.data(), c.size() * sizeof(Corner)), ib(x.wide ? static_cast<const void*>(wide.data()) : index.data(), index.size() * (x.wide ? 4 : 2));
    const float uniform[4] = {0.25f, 0.5f, 0.75f, 0.6f};
    Both ub(uniform, 16);
    Image t = image(formatNamed("RGBA8Unorm"), MTLTextureType2D, 32, 32, 1, x.mips ? 6 : 1, rng);
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear, sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat, sd.mipFilter = x.mips ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNotMipmapped;
    arcturus_engine_sampler_desc od{};
    od.min_filter = od.mag_filter = 1, od.s_address = od.t_address = 2, od.normalized_coordinates = 1, od.lod_max_clamp = 1000, od.max_anisotropy = 1, od.mip_filter = x.mips ? 2 : 0;
    arcturus_engine_sampler* os = arcturus_engine_sampler_new(gDevice, &od);
    id<MTLSamplerState> ms = [gMetal newSamplerStateWithDescriptor:sd];

    MTLRenderPassDescriptor* rd = [MTLRenderPassDescriptor new];
    arcturus_engine_render_pass pass{};
    std::vector<Image> out, many;
    const uint32_t slice = x.kind != MTLTextureType2D ? 4 : 0;
    for (size_t k = 0; k < x.color.size(); k++) {
        const Format& f = formatNamed(x.color[k]);
        out.push_back(image(f, x.kind, x.size, x.size, x.kind != MTLTextureType2D ? 6 : 1, 1, rng, false, 1, true));
        if (x.samples > 1) many.push_back(image(f, MTLTextureType2DMultisample, x.size, x.size, 1, 1, rng, false, x.samples, true));
        const Image& into = x.samples > 1 ? many.back() : out.back();
        if (into.ours == nullptr || out.back().ours == nullptr) return refused(x.name, "attachment");
        MTLRenderPassColorAttachmentDescriptor* a = rd.colorAttachments[k];
        a.texture = into.metal, a.loadAction = MTLLoadActionClear, a.clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.4), a.storeAction = MTLStoreActionStore;
        if (x.samples > 1) a.resolveTexture = out.back().metal, a.storeAction = MTLStoreActionMultisampleResolve, pass.resolve[k] = out.back().ours;
        const double clear[4] = {0.1, 0.2, 0.3, 0.4};
        const uint32_t drawn = x.samples > 1 ? 0 : slice;   // (what is resolved lands in the slice)
        if (x.samples > 1) x.kind == MTLTextureType3D ? a.resolveDepthPlane = slice : a.resolveSlice = slice, pass.resolve_slice[k] = slice;
        else x.kind == MTLTextureType3D ? a.depthPlane = slice : a.slice = slice;
        if (k == 0) {
            pass.color0_slice = drawn;
            pass.color0 = into.ours, pass.load_action = 2, pass.store_action = x.samples > 1 ? 0 : 1;
            memcpy(pass.clear_color, clear, sizeof clear);
        } else {
            pass.more[k - 1].slice = drawn;
            pass.more[k - 1].texture = into.ours, pass.more[k - 1].load_action = 2, pass.more[k - 1].store_action = x.samples > 1 ? 0 : 1;
            memcpy(pass.more[k - 1].clear_color, clear, sizeof clear);
        }
    }
    rd.renderTargetWidth = pass.target_width = x.area[0], rd.renderTargetHeight = pass.target_height = x.area[1];
    id<MTLDepthStencilState> ds = nil;
    Image deep;                                  // the resolved depth, and the kernel that puts it into DEPTHS
    Kernel taken;
    Both depths(nullptr, size_t(x.size) * x.size * 4), between(nullptr, 4 * 53 * 41);
    if (x.depth != MTLPixelFormatInvalid) {
        const uint32_t deepSize = x.deep != 0 ? x.deep : x.size;
        MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:x.depth width:deepSize height:deepSize mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget, dd.storageMode = MTLStorageModePrivate;
        if (x.samples > 1) dd.textureType = MTLTextureType2DMultisample, dd.sampleCount = x.samples;
        rd.depthAttachment.texture = [gMetal newTextureWithDescriptor:dd];
        rd.depthAttachment.loadAction = MTLLoadActionClear, rd.depthAttachment.clearDepth = 1, rd.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.depth = x.samples > 1 ? arcturus_engine_texture_new_multisample(gDevice, unsigned(x.depth), deepSize, deepSize, x.samples, 4) : arcturus_engine_texture_new(gDevice, 2, unsigned(x.depth), deepSize, deepSize, 4);
        if (pass.depth == nullptr) return refused(x.name, "depth");
        pass.depth_load_action = 2, pass.clear_depth = 1, pass.depth_state_set = 1, pass.depth_compare = unsigned(x.compare), pass.depth_write = 1;
        MTLDepthStencilDescriptor* sd2 = [MTLDepthStencilDescriptor new];
        sd2.depthCompareFunction = x.compare, sd2.depthWriteEnabled = YES;
        ds = [gMetal newDepthStencilStateWithDescriptor:sd2];
        if (x.stencil != 0) {
            pass.clear_depth = rd.depthAttachment.clearDepth = 0.5;
            rd.stencilAttachment.texture = rd.depthAttachment.texture;
            rd.stencilAttachment.loadAction = MTLLoadActionClear, rd.stencilAttachment.clearStencil = 3, rd.stencilAttachment.storeAction = MTLStoreActionDontCare;
            pass.stencil = pass.depth, pass.stencil_load_action = 2, pass.clear_stencil = 3, pass.stencil_state_set = 1;
            std::mt19937 faces(x.stencil);
            // (one that never passes, or masks that leave nothing, make a dull picture: half of the masks are whole)
            auto face = [&](decltype(pass.stencil_front)* to) {
                const unsigned masks[4] = {0xff, 0xff, 3, 0x86};
                *to = {1 + unsigned(faces() % 7), unsigned(faces() % 8), unsigned(faces() % 8), unsigned(faces() % 8), masks[faces() % 4], masks[faces() % 4]};
                MTLStencilDescriptor* d = [MTLStencilDescriptor new];
                d.stencilCompareFunction = MTLCompareFunction(to->compare), d.stencilFailureOperation = MTLStencilOperation(to->stencil_fail);
                d.depthFailureOperation = MTLStencilOperation(to->depth_fail), d.depthStencilPassOperation = MTLStencilOperation(to->pass);
                d.readMask = to->read_mask, d.writeMask = to->write_mask;
                return d;
            };
            sd2.frontFaceStencil = face(&pass.stencil_front), sd2.backFaceStencil = face(&pass.stencil_back);
            pass.stencil_front_reference = faces() % 6, pass.stencil_back_reference = faces() % 6;
            ds = [gMetal newDepthStencilStateWithDescriptor:sd2];
        }
        if (x.resolveDepth >= 0 || x.copyDepth) {
            dd.textureType = MTLTextureType2D, dd.sampleCount = 1, dd.usage |= MTLTextureUsageShaderRead;
            deep.metal = [gMetal newTextureWithDescriptor:dd];
            deep.ours = arcturus_engine_texture_new(gDevice, 2, unsigned(x.depth), x.size, x.size, 5);
            taken = kernel("kernel void k(depth2d<float> d [[texture(0)]], device float *o [[buffer(0)]], uint2 t [[thread_position_in_grid]]) { o[t.y * d.get_width() + t.x] = d.read(t); }", x.name);
            if (taken.ours == nullptr || deep.ours == nullptr) return;
            pass.depth_store_action = 1;
        }
        if (x.copyDepth) rd.depthAttachment.storeAction = MTLStoreActionStore;
        if (x.resolveDepth >= 0) {
            rd.depthAttachment.resolveTexture = deep.metal, rd.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
            rd.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilter(x.resolveDepth);
        }
    }
    const float constant[4] = {0.3f, 0.6f, 0.9f, 0.5f};
    memcpy(pass.blend_color, constant, 16);
    pass.cull_mode = unsigned(x.cull);
    pass.winding = x.turned, pass.depth_clamp = x.clampDepth, pass.outlined = x.outlined;
    pass.depth_bias = x.bias[0], pass.depth_bias_slope = x.bias[1], pass.depth_bias_clamp = x.bias[2];
    const bool all = x.window[2] == 0;
    const arcturus_engine_viewport vp{x.window[0], x.window[1], all ? (x.area[0] != 0 ? x.area[0] : x.size) : x.window[2], all ? (x.area[1] != 0 ? x.area[1] : x.size) : x.window[3], x.window[4], x.window[5]};
    const arcturus_engine_scissor sc{x.scissor[0], x.scissor[1], x.scissor[2], x.scissor[3]};
    const uint32_t count = uint32_t(c.size()) - x.from;
    Both counted(nullptr, 16);
    memset(arcturus_engine_buffer_contents(counted.ours), 0, 16);
    if (x.counting != 0) {
        rd.visibilityResultBuffer = counted.metal;
        pass.visibility = counted.ours, pass.visibility_mode = unsigned(x.counting), pass.visibility_offset = 8, pass.visibility_reset = 1;
    }
    const uint32_t plain[4] = {count, x.instances, x.from, x.fromInstance}, named[5] = {count, x.instances, 0, x.from, x.fromInstance};
    Both arguments(x.indexed ? named : plain, x.indexed ? sizeof named : sizeof plain);

    id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
    id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rd];
    [en setRenderPipelineState:mp];
    if (ds != nil) [en setDepthStencilState:ds];
    if (x.stencil != 0) [en setStencilFrontReferenceValue:pass.stencil_front_reference backReferenceValue:pass.stencil_back_reference];
    [en setCullMode:x.cull], [en setBlendColorRed:constant[0] green:constant[1] blue:constant[2] alpha:constant[3]];
    [en setVertexBuffer:vb.metal offset:0 atIndex:0], [en setVertexBuffer:ub.metal offset:0 atIndex:1], [en setFragmentBuffer:ub.metal offset:0 atIndex:0];
    [en setFragmentTexture:t.metal atIndex:0], [en setFragmentSamplerState:ms atIndex:0];
    [en setFrontFacingWinding:x.turned ? MTLWindingCounterClockwise : MTLWindingClockwise], [en setDepthClipMode:x.clampDepth ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
    [en setTriangleFillMode:x.outlined ? MTLTriangleFillModeLines : MTLTriangleFillModeFill], [en setDepthBias:x.bias[0] slopeScale:x.bias[1] clamp:x.bias[2]];
    [en setViewport:MTLViewport{vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar}];
    if (sc.width != 0) [en setScissorRect:MTLScissorRect{sc.x, sc.y, sc.width, sc.height}];
    if (x.counting != 0) [en setVisibilityResultMode:MTLVisibilityResultMode(x.counting) offset:8];
    const MTLIndexType indices = x.wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
    if (x.indirect && x.indexed) [en drawIndexedPrimitives:x.primitive indexType:indices indexBuffer:ib.metal indexBufferOffset:0 indirectBuffer:arguments.metal indirectBufferOffset:0];
    else if (x.indirect) [en drawPrimitives:x.primitive indirectBuffer:arguments.metal indirectBufferOffset:0];
    else if (x.indexed) [en drawIndexedPrimitives:x.primitive indexCount:count indexType:indices indexBuffer:ib.metal indexBufferOffset:0 instanceCount:x.instances baseVertex:x.from baseInstance:x.fromInstance];
    else [en drawPrimitives:x.primitive vertexStart:x.from vertexCount:count instanceCount:x.instances baseInstance:x.fromInstance];
    [en endEncoding];
    // (the rows of the part that goes last start off a multiple of 16 and are no multiple of 256 bytes apart)
    const uint32_t n = x.size, rowsAt = 4 * (3 * n + 5), row = 4 * n;
    if (x.copyDepth) {
        MTLRenderPassDescriptor* clear = [MTLRenderPassDescriptor renderPassDescriptor];
        clear.depthAttachment.texture = deep.metal, clear.depthAttachment.loadAction = MTLLoadActionClear, clear.depthAttachment.clearDepth = 0.25;
        clear.depthAttachment.storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:clear] endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:rd.depthAttachment.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(n / 8, n / 5, 0) sourceSize:MTLSizeMake(n / 2, n / 3, 1)
                  toTexture:deep.metal destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(n / 4, 3, 0)];
        MTLTextureDescriptor* ld = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:x.depth width:n height:n mipmapped:NO];
        ld.textureType = MTLTextureType2DArray, ld.arrayLength = 3, ld.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ld.storageMode = MTLStorageModePrivate;
        id<MTLTexture> layers = [gMetal newTextureWithDescriptor:ld];
        [be copyFromTexture:rd.depthAttachment.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(n, n, 1)
                  toTexture:layers destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:layers sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 7, 0) sourceSize:MTLSizeMake(50, 40, 1)
                  toTexture:layers destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:layers sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(50, 40, 1)
                   toBuffer:between.metal destinationOffset:12 destinationBytesPerRow:4 * 53 destinationBytesPerImage:4 * 53 * 40];
        [be copyFromBuffer:between.metal sourceOffset:12 sourceBytesPerRow:4 * 53 sourceBytesPerImage:4 * 53 * 40 sourceSize:MTLSizeMake(50, 40, 1)
                 toTexture:deep.metal destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(5, n - 45, 0)];
        [be copyFromTexture:deep.metal sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(n, n, 1)
                   toBuffer:depths.metal destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * n];
        [be copyFromTexture:rd.depthAttachment.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(n / 3, n / 3, 0) sourceSize:MTLSizeMake(21, 11, 1)
                   toBuffer:depths.metal destinationOffset:rowsAt destinationBytesPerRow:row destinationBytesPerImage:row * 11];
        [be endEncoding];
    } else if (deep.metal != nil) {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:taken.metal], [ce setTexture:deep.metal atIndex:0], [ce setBuffer:depths.metal offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(x.size, x.size, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
    }
    [cb commit], [cb waitUntilCompleted];

    arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
    arcturus_engine_buffer *vbs[2] = {vb.ours, ub.ours}, *fbs[1] = {ub.ours};
    const uint64_t zero[2] = {0, 0};
    const arcturus_engine_scissor* cut = sc.width != 0 ? &sc : nullptr;
    if (x.indirect) arcturus_engine_cb_set_indirect(mine, arguments.ours, 0);
    const int ok = x.indexed ? arcturus_engine_cb_draw_indexed(mine, op, &pass, &vp, cut, unsigned(x.primitive), count, x.wide, ib.ours, 0, x.instances, int(x.from), x.fromInstance, vbs, zero, 2, fbs, zero, 1, &t.ours, 1, &os, 1)
                             : arcturus_engine_cb_draw3(mine, op, &pass, &vp, cut, unsigned(x.primitive), x.from, count, x.instances, x.fromInstance, vbs, zero, 2, fbs, zero, 1, &t.ours, 1, &os, 1);
    if (ok != 0) return refused(x.name, "draw");
    const uint64_t grid[3] = {x.size, x.size, 1}, group[3] = {8, 8, 1};
    if (x.copyDepth) {
        arcturus_engine_render_pass clear{};
        arcturus_engine_texture* layers = arcturus_engine_texture_new_array(gDevice, unsigned(x.depth), n, n, 3, 5);
        if (layers == nullptr) return refused(x.name, "layers");
        clear.depth = deep.ours, clear.depth_load_action = 2, clear.clear_depth = 0.25, clear.depth_store_action = 1;
        if (arcturus_engine_cb_clear(mine, &clear) != 0 ||
            arcturus_engine_cb_copy_slice(mine, pass.depth, 0, 0, n / 8, n / 5, n / 2, n / 3, deep.ours, 0, 0, n / 4, 3) != 0 ||
            arcturus_engine_cb_copy_slice(mine, pass.depth, 0, 0, 0, 0, n, n, layers, 2, 0, 0, 0) != 0 ||
            arcturus_engine_cb_copy_slice(mine, layers, 2, 0, 3, 7, 50, 40, layers, 1, 0, 0, 0) != 0 ||
            arcturus_engine_cb_copy_rows_out(mine, between.ours, 12, 4 * 53, 4 * 53 * 40, layers, 0, 0, 0, 1, 50, 40, 1) != 0 ||
            arcturus_engine_cb_copy_rows_in(mine, between.ours, 12, 4 * 53, 4 * 53 * 40, deep.ours, 0, 5, n - 45, 0, 50, 40, 1) != 0 ||
            arcturus_engine_cb_copy_rows_out(mine, depths.ours, 0, row, row * n, deep.ours, 0, 0, 0, 0, n, n, 1) != 0 ||
            arcturus_engine_cb_copy_rows_out(mine, depths.ours, rowsAt, row, row * 11, pass.depth, 0, n / 3, n / 3, 0, 21, 11, 1) != 0) return refused(x.name, "copy");
    } else if (deep.metal != nil && (arcturus_engine_cb_resolve_depth(mine, pass.depth, deep.ours, 0, 0, x.area[0], x.area[1], unsigned(x.resolveDepth)) != 0 ||
                              arcturus_engine_cb_dispatch_threads(mine, taken.ours, grid, group, &depths.ours, zero, 1, &deep.ours, 1, nullptr, 0) != 0)) return refused(x.name, "resolve");
    arcturus_engine_cb_commit(mine, nullptr, nullptr);
    arcturus_engine_cb_wait(mine);
    if (arcturus_engine_cb_status(mine) != ARCTURUS_ENGINE_COMPLETED) return refused(x.name, "run");
    if (x.counting != 0) {
        const uint64_t a = counted.a<uint64_t>()[1], b = counted.b<uint64_t>()[1];
        const uint64_t apart = a > b ? a - b : b - a;
        const bool right = x.counting == 1 ? (a != 0) == (b != 0) : a != 0 && double(apart) <= 0.002 * double(a);
        result((std::string(x.name) + "-counted").c_str(), right ? 0 : 1, 1, "Metal " + std::to_string(a) + ", here " + std::to_string(b));
    }
    if (deep.metal != nil) {
        const size_t all = size_t(x.size) * x.size;
        size_t wrong = 0;
        std::string first;
        for (size_t i = 0; i < all; i++) {
            const float a = depths.a<float>()[i], b = depths.b<float>()[i];
            // (past the pass's own target nothing is resolved, and what a new texture holds there is anybody's)
            if ((x.area[0] != 0 && i % x.size >= x.area[0]) || (x.area[1] != 0 && i / x.size >= x.area[1])) continue;
            if (std::fabs(a - b) <= x.depthTolerance) continue;
            if (wrong++ < 3) first += " (" + std::to_string(i % x.size) + ", " + std::to_string(i / x.size) + ") Metal " + std::to_string(a) + ", here " + std::to_string(b);
        }
        result((std::string(x.name) + (x.copyDepth ? "-copied" : "-resolved")).c_str(), double(wrong) <= x.share * double(all) ? 0 : wrong, all, first);
    }

    for (size_t k = 0; k < x.color.size(); k++) {
        const Format& f = formatNamed(x.color[k]);
        const size_t bytes = size_t(x.size) * x.size * f.bytes;
        std::vector<uint8_t> a(bytes), b(bytes);
        const bool planes = x.kind == MTLTextureType3D;
        [out[k].metal getBytes:a.data() bytesPerRow:x.size * f.bytes bytesPerImage:planes ? bytes : 0 fromRegion:MTLRegionMake3D(0, 0, planes ? slice : 0, x.size, x.size, 1) mipmapLevel:0 slice:planes ? 0 : slice];
        if (x.kind == MTLTextureType2D) arcturus_engine_texture_read(out[k].ours, 0, 0, x.size, x.size, b.data(), x.size * f.bytes);
        else arcturus_engine_texture_read_3d(out[k].ours, 0, 0, 0, slice, x.size, x.size, 1, b.data(), x.size * f.bytes, bytes);
        size_t wrong = 0, painted = 0;
        std::string first;
        for (size_t i = 0; i < size_t(x.size) * x.size; i++) {
            if (x.deep != 0 && (i % x.size >= x.deep || i / x.size >= x.deep)) continue;
            double worst = 0;
            const uint8_t *pa = &a[i * f.bytes], *pb = &b[i * f.bytes];
            painted += memcmp(pa, a.data(), f.bytes) != 0;
            for (uint32_t n = 0; n < f.bytes;) {
                if (f.kind == Format::kFloat32) { float fa, fb; memcpy(&fa, pa + n, 4), memcpy(&fb, pb + n, 4); worst = std::max(worst, 255.0 * std::fabs(fa - fb)); n += 4; }
                else if (f.kind == Format::kFloat16) { __fp16 ha, hb; memcpy(&ha, pa + n, 2), memcpy(&hb, pb + n, 2); worst = std::max(worst, 255.0 * std::fabs(double(ha) - double(hb))); n += 2; }
                else if (f.kind == Format::kPacked) { uint32_t wa, wb; memcpy(&wa, pa, 4), memcpy(&wb, pb, 4); for (uint32_t s3 = 0; s3 < 30; s3 += 10) worst = std::max(worst, std::abs(int(wa >> s3 & 1023) - int(wb >> s3 & 1023)) / 4.0); n += f.bytes; }
                else { worst = std::max(worst, double(std::abs(int(pa[n]) - int(pb[n])))); n++; }
            }
            if (worst <= x.tolerance) continue;
            if (wrong++ < 3) {
                char text[200];
                snprintf(text, sizeof text, "\n         at (%zu, %zu): Metal %02x%02x%02x%02x, here %02x%02x%02x%02x", i % x.size, i / x.size, pa[0], pa[1 % f.bytes], pa[2 % f.bytes], pa[3 % f.bytes], pb[0], pb[1 % f.bytes], pb[2 % f.bytes], pb[3 % f.bytes]);
                first += text;
            }
        }
        const size_t all = size_t(x.size) * x.size;
        if (painted < all / 20) std::printf("       %s draws next to nothing\n", x.name), gFailed++;
        if (double(wrong) <= x.share * double(all)) wrong = 0;
        result((std::string(x.name) + (k ? "-color" + std::to_string(k) : "")).c_str(), wrong, all, first);
        if (wrong && getenv("SAVE") != nullptr && f.bytes == 4) {
            for (int side = 0; side < 2; side++) {
                const std::string path = std::string(getenv("SAVE")) + "/" + x.name + (side ? "-here.ppm" : "-metal.ppm");
                FILE* file = fopen(path.c_str(), "wb");
                fprintf(file, "P6 %u %u 255\n", x.size, x.size);
                for (size_t i = 0; i < all; i++) { const uint8_t* q = side ? &b[i * 4] : &a[i * 4]; const uint8_t rgb[3] = {q[2], q[1], q[0]}; fwrite(rgb, 1, 3, file); }
                fclose(file);
            }
        }
    }
}

// Each format an attribute may lie in memory as, a vertex a point and a point a pixel: the bits a vertex stage is given of random
// bytes, in a channel the format has and in one it has not
void vertices() {
    const uint32_t n = 64, count = n * n, stride = 24;
    std::mt19937 rng(77);
    std::vector<uint8_t> bytes(size_t(count) * stride);
    for (uint8_t& b : bytes) b = uint8_t(rng());
    Both vb(bytes.data(), bytes.size());
    for (unsigned format = 1; format <= 54; format++) {
        if (format == 43 || format == 44) continue;   // (no such ones; 55, RGB9E5, is one Adreno's fetch has not)
        const std::string name = "vertex-format-" + std::to_string(format);
        if (!wanted(name.c_str())) continue;
        // (MTLVertexFormat's whole numbers: 1 to 6, 13 to 18, 32 to 39 and the single ones of 8 and 16 bits)
        const bool with = (format >= 1 && format <= 3) || (format >= 13 && format <= 15) || (format >= 36 && format <= 39) || format == 45 || format == 49;
        const bool sign = (format >= 4 && format <= 6) || (format >= 16 && format <= 18) || (format >= 32 && format <= 35) || format == 46 || format == 50;
        const std::string type = with ? "uint4" : sign ? "int4" : "float4";
        const std::string source = "struct A { " + type + " a [[attribute(3)]]; };\nstruct In { float4 position [[position]]; uint4 a [[flat]]; float size [[point_size]]; };\n"
            "vertex In v(A a [[stage_in]], uint i [[vertex_id]]) { In o; o.position = float4((float2(i % 64, i / 64) + 0.5f) / 32 * float2(1, -1) + float2(-1, 1), 0, 1);\n"
            "  o.a = as_type<uint4>(a.a); o.size = 1; return o; }\n"
            "struct Stage { float4 position [[position]]; uint4 a [[flat]]; };\nfragment uint4 f(Stage in [[stage_in]]) { return in.a; }\n";
        id<MTLLibrary> l = library(source, name.c_str());
        if (l == nil) { gRan++; continue; }
        id<MTLFunction> vf = [l newFunctionWithName:@"v"], ff = [l newFunctionWithName:@"f"];
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vf, pd.fragmentFunction = ff, pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Uint;
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[3].format = MTLVertexFormat(format), vd.attributes[3].offset = 4, vd.attributes[3].bufferIndex = 5;
        vd.layouts[5].stride = stride;
        pd.vertexDescriptor = vd;
        NSError* e = nil;
        id<MTLRenderPipelineState> mp = [gMetal newRenderPipelineStateWithDescriptor:pd error:&e];
        if (mp == nil) { std::printf("FAIL %s: %s\n", name.c_str(), e.description.UTF8String); gRan++, gFailed++; continue; }
        NSData *va = airOf(vf), *fa = airOf(ff);
        arcturus_engine_program* op = arcturus_engine_program_new_bitcode_samples(va.bytes, va.length, nullptr, 0, fa.bytes, fa.length, nullptr, 0, nullptr, 0, unsigned(MTLPixelFormatRGBA32Uint), 1);
        if (op == nullptr) { refused(name.c_str(), "program"); continue; }
        arcturus_engine_program_set_vertex_attribute(op, 3, format, 4, 5);
        arcturus_engine_program_set_vertex_layout(op, 5, stride, 1, 1);
        Image out = image(formatNamed("RGBA32Uint"), MTLTextureType2D, n, n, 1, 1, rng, false, 1, true);
        MTLRenderPassDescriptor* rd = [MTLRenderPassDescriptor new];
        rd.colorAttachments[0].texture = out.metal, rd.colorAttachments[0].loadAction = MTLLoadActionClear, rd.colorAttachments[0].storeAction = MTLStoreActionStore;
        arcturus_engine_render_pass pass{};
        pass.color0 = out.ours, pass.load_action = 2, pass.store_action = 1;
        id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rd];
        [en setRenderPipelineState:mp], [en setVertexBuffer:vb.metal offset:0 atIndex:5];
        [en drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:count];
        [en endEncoding], [cb commit], [cb waitUntilCompleted];
        arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
        arcturus_engine_buffer* vbs[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, vb.ours};
        const uint64_t zero[6] = {};
        const arcturus_engine_viewport vp{0, 0, double(n), double(n), 0, 1};
        if (arcturus_engine_cb_draw2(mine, op, &pass, &vp, nullptr, 0, 0, count, 1, vbs, zero, 6, nullptr, nullptr, 0, nullptr, 0, nullptr, 0) != 0) { refused(name.c_str(), "draw"); continue; }
        arcturus_engine_cb_commit(mine, nullptr, nullptr), arcturus_engine_cb_wait(mine);
        if (arcturus_engine_cb_status(mine) != ARCTURUS_ENGINE_COMPLETED) { refused(name.c_str(), "run"); continue; }
        std::vector<uint32_t> a(4 * count), b(4 * count);
        [out.metal getBytes:a.data() bytesPerRow:16 * n fromRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:0];
        arcturus_engine_texture_read(out.ours, 0, 0, n, n, b.data(), 16 * n);
        size_t wrong = 0;
        std::string first;
        for (size_t i = 0; i < a.size(); i++) {
            if (errorOf(a[i], b[i], !with && !sign) <= 1.2e-7) continue;
            char text[160];
            snprintf(text, sizeof text, "\n         channel %zu of vertex %zu: Metal %08x (%g), here %08x (%g)", i % 4, i / 4, a[i], asFloat(a[i]), b[i], asFloat(b[i]));
            if (wrong++ < 3) first += text;
        }
        result(name.c_str(), wrong, a.size(), first);
        arcturus_engine_cb_free(mine), arcturus_engine_program_free(op);
    }
}

void pictures() {
    Scene s{"flat", "return in.flat_;"};
    draws(s);
    s = Scene{"smooth", "return in.color;"}, draws(s);
    s = Scene{"one-sample-pipeline", "return in.color;"}; s.samples = 4, s.madeFor = 1, draws(s);
    s = Scene{"four-sample-pipeline", "return in.color;"}; s.madeFor = 4, draws(s);
    s = Scene{"linear", "return float4(in.linear, 1);"}; s.perspective = true, s.clipped = false, draws(s);   // (past a clipped corner "linear in the window" is each GPU's own)
    s = Scene{"perspective", "return in.color;"}; s.perspective = true, draws(s);
    s = Scene{"depth", "return in.color;"}; s.depth = MTLPixelFormatDepth32Float, draws(s);
    s = Scene{"depth-perspective", "return in.color;"}; s.depth = MTLPixelFormatDepth32Float, s.perspective = true, draws(s);
    s = Scene{"depth-not-equal", "return in.color;"}; s.depth = MTLPixelFormatDepth32Float, s.compare = MTLCompareFunctionNotEqual, draws(s);
    s = Scene{"texture", "return t.sample(s, in.uv);"}; s.tolerance = 6, draws(s);
    s = Scene{"texture-mips", "return t.sample(s, in.uv * 4);"}; s.mips = true, s.tolerance = 12, s.share = 0.15, draws(s);   // (noise for a texture, and Apple's level is nearer the ellipse's)
    s = Scene{"lod", "return float4(t.calculate_unclamped_lod(s, in.uv * 4) / 8, t.calculate_clamped_lod(s, in.uv * 40) / 8, 0, 1);"}; s.mips = true, s.tolerance = 16, draws(s);   // (half a level)
    s = Scene{"texture-tinted", "return t.sample(s, in.uv) * in.color * u;"}; s.tolerance = 4, draws(s);
    s = Scene{"over", "return float4(in.color.rgb * in.color.a, in.color.a);"}; s.blend[0] = 0, s.blend[2] = 1, s.blend[3] = 5, s.blend[4] = 1, s.blend[5] = 5, s.tolerance = 4, draws(s);
    s = Scene{"blend-constant", "return in.color;"}; s.blend[0] = 1, s.blend[1] = 4, s.blend[2] = 11, s.blend[3] = 14, s.tolerance = 4, draws(s);
    s = Scene{"blend-float", "return in.color;"}; s.color = {"RGBA16Float"}, s.blend[0] = 0, s.blend[2] = 4, s.blend[3] = 5, s.blend[4] = 1, s.blend[5] = 1, draws(s);
    s = Scene{"blend-srgb", "return in.color;"}; s.color = {"BGRA8Unorm_sRGB"}, s.blend[0] = 0, s.blend[2] = 4, s.blend[3] = 5, s.blend[4] = 1, s.blend[5] = 5, s.tolerance = 5, draws(s);
    s = Scene{"two-sources", "Out o; o.a = in.color; o.b = in.flat_; return o;", "struct Out { float4 a [[color(0), index(0)]]; float4 b [[color(0), index(1)]]; };", "Out"};
    s.blend[0] = 0, s.blend[2] = 1, s.blend[3] = 16, s.blend[4] = 1, s.blend[5] = 18, s.tolerance = 4, draws(s);
    s = Scene{"discard", "if (in.color.r < 0.5f) discard_fragment(); return in.color;"}; s.depth = MTLPixelFormatDepth32Float, draws(s);
    s = Scene{"depth-output", "Out o; o.c = in.color; o.d = in.color.g; return o;", "struct Out { float4 c [[color(0)]]; float d [[depth(any)]]; };", "Out"}; s.depth = MTLPixelFormatDepth32Float, draws(s);
    s = Scene{"derivatives", "return float4(abs(dfdx(in.uv.x)) * 20, abs(dfdy(in.uv.y)) * 20, fwidth(in.color.r) * 10, 1);"}; s.tolerance = 3, draws(s);
    s = Scene{"position", "return float4(in.position.xy / 240, in.position.z, in.position.w);"}; s.color = {"RGBA32Float"}, s.perspective = true, s.share = 0.004, draws(s);
    s = Scene{"front", "return front ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1);"}, draws(s);
    s = Scene{"cull-front", "return in.color;"}; s.cull = MTLCullModeFront, draws(s);
    s = Scene{"cull-back", "return in.color;"}; s.cull = MTLCullModeBack, draws(s);
    s = Scene{"points", "return float4(point, in.color.r, 1);"}; s.primitive = MTLPrimitiveTypePoint, s.triangles = 120, draws(s);
    s = Scene{"lines", "return in.color;"}; s.primitive = MTLPrimitiveTypeLine, s.triangles = 160, s.share = 0.01, draws(s);
    s = Scene{"strip", "return in.color;"}; s.primitive = MTLPrimitiveTypeTriangleStrip, s.triangles = 8, draws(s);
    s = Scene{"indexed", "return in.color;"}; s.indexed = true, draws(s);
    s = Scene{"instances", "return in.color;"}; s.instances = 5, s.triangles = 10, draws(s);
    s = Scene{"targets", "Out o; o.a = in.color; o.b = in.flat_; o.c = in.color * 3 - 1; return o;", "struct Out { float4 a [[color(0)]]; float4 b [[color(1)]]; float4 c [[color(2)]]; };", "Out"}; s.color = {"BGRA8Unorm", "RGB10A2Unorm", "RGBA16Float"}, draws(s);
    s = Scene{"reads-target", "return float4(mix(there.rgb, in.color.bgr, 0.5f), 1);"}; s.tolerance = 6, draws(s);
    for (const auto& [name, kind] : {std::pair<const char*, MTLTextureType>{"layer", MTLTextureType2DArray}, {"face", MTLTextureTypeCube}, {"plane", MTLTextureType3D}}) {
        const std::string into = std::string("into-") + name, reads = std::string("reads-target-") + name;
        s = Scene{into.c_str(), "return in.color;"}; s.kind = kind, draws(s);
        s = Scene{reads.c_str(), "return float4(mix(there.rgb, in.color.bgr, 0.5f), 1);"}; s.kind = kind, s.tolerance = 6, draws(s);
        const std::string resolves = std::string("resolves-into-") + name;
        s = Scene{resolves.c_str(), "return in.color;"}; s.kind = kind, s.samples = 4, draws(s);
    }
    s = Scene{"area", "return in.color;"}; s.area[0] = 128, s.area[1] = 64, draws(s);
    s = Scene{"area-width", "return in.color;"}; s.area[0] = 64, draws(s);
    s = Scene{"area-samples", "return in.color;"}; s.area[0] = 192, s.area[1] = 128, s.samples = 4, draws(s);
    s = Scene{"area-window", "return in.color;"}; s.area[0] = 128, s.area[1] = 128, s.window[2] = s.window[3] = 240, draws(s);
    s = Scene{"area-depth", "return in.color;"}; s.area[0] = 192, s.area[1] = 64, s.depth = MTLPixelFormatDepth32Float, draws(s);
    s = Scene{"area-depth-resolved", "return in.color;"}; s.area[0] = s.area[1] = 128, s.samples = 4, s.depth = MTLPixelFormatDepth32Float, s.share = 0.02, s.tolerance = 3, s.resolveDepth = 1, draws(s);
    s = Scene{"area-reads-target", "return float4(mix(there.rgb, in.color.bgr, 0.5f), 1);"}; s.area[0] = s.area[1] = 128, s.tolerance = 6, draws(s);
    s = Scene{"reads-target-samples", "return float4(mix(there.rgb, in.color.bgr, 0.5f), 1);"}; s.samples = 4, s.tolerance = 6, draws(s);
    s = Scene{"reads-targets", "Out o; o.a = float4(mix(beside.rgb, in.color.rgb, 0.5f), 1); o.b = float4(mix(there.bgr, in.color.gbr, 0.5f), 1); return o;", "struct Out { float4 a [[color(0)]]; float4 b [[color(1)]]; };", "Out"}; s.color = {"BGRA8Unorm", "RGBA16Float"}, s.tolerance = 6, draws(s);
    s = Scene{"samples-2", "return in.color;"}; s.samples = 2, s.share = 0.02, s.tolerance = 3, draws(s);
    s = Scene{"samples-4", "return in.color;"}; s.samples = 4, s.share = 0.02, s.tolerance = 3, draws(s);
    s = Scene{"samples-4-depth", "return in.color;"}; s.samples = 4, s.depth = MTLPixelFormatDepth32Float, s.share = 0.02, s.tolerance = 3, draws(s);
    s = Scene{"per-sample", "return float4(float(sample_) / 3, in.color.gba);"}; s.samples = 4, s.share = 0.02, s.tolerance = 3, draws(s);
    for (uint32_t samples : {2u, 4u}) {
        for (int filter = 0; filter < 3; filter++) {
            const std::string name = "samples-" + std::to_string(samples) + "-depth-" + (filter == 0 ? "first" : filter == 1 ? "least" : "greatest");
            s = Scene{name.c_str(), "return in.color;"}; s.samples = samples, s.depth = MTLPixelFormatDepth32Float, s.share = 0.02, s.tolerance = 3, s.resolveDepth = filter, draws(s);
        }
    }
    s = Scene{"depth-copy", "return in.color;"}; s.depth = MTLPixelFormatDepth32Float, s.copyDepth = true, draws(s);
    // (the seeds whose picture has something to compare)
    for (uint32_t seed : {2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14, 16, 17, 18, 19, 20, 23, 24, 25, 26, 28, 30, 48, 60}) {
        const std::string name = "stencil-" + std::to_string(seed);
        s = Scene{name.c_str(), "return in.color;"}; s.stencil = seed, s.depth = MTLPixelFormatDepth32Float_Stencil8, s.compare = MTLCompareFunction(1 + seed % 7);
        if (seed % 6 == 0) s.samples = 4, s.share = 0.03, s.tolerance = 3;
        draws(s);
    }
    const MTLPixelFormat deep = MTLPixelFormatDepth32Float;
    const auto here = "return float4(in.color.rgb, 1);";
    s = Scene{"scissor", here}; s.scissor[0] = 31, s.scissor[1] = 57, s.scissor[2] = 101, s.scissor[3] = 77, draws(s);
    s = Scene{"viewport", here}; s.window[0] = 20.5, s.window[1] = 33.25, s.window[2] = 150.5, s.window[3] = 99, s.triangles = 20, draws(s);
    s = Scene{"viewport-past-the-target", here}; s.window[0] = -60, s.window[1] = -31, s.window[2] = 400, s.window[3] = 300, draws(s);
    s = Scene{"viewport-and-scissor", here}; s.window[0] = 40, s.window[1] = 10, s.window[2] = 120, s.window[3] = 200, s.scissor[0] = 90, s.scissor[1] = 0, s.scissor[2] = 150, s.scissor[3] = 101, draws(s);
    s = Scene{"depth-range", "return float4(in.position.z, 0, 0, 1);"}; s.color = {"RGBA32Float"}, s.window[2] = s.window[3] = 240, s.window[4] = 0.25, s.window[5] = 0.75, s.depth = deep, draws(s);
    s = Scene{"depth-range-turned", "return float4(in.position.z, 0, 0, 1);"}; s.color = {"RGBA32Float"}, s.window[2] = s.window[3] = 240, s.window[4] = 1, s.window[5] = 0, s.depth = deep, draws(s);
    s = Scene{"depth-smaller", here}; s.depth = deep, s.deep = 101, draws(s);
    s = Scene{"depth-smaller-samples", here}; s.depth = deep, s.deep = 160, s.samples = 4, s.share = 0.02, s.tolerance = 3, draws(s);
    s = Scene{"depth-larger", here}; s.depth = deep, s.deep = 333, draws(s);
    const auto beyond = "  o.position.z = o.position.z * 2.5f - 0.7f * o.position.w;\n";
    s = Scene{"depth-clipped", here, "", "float4", beyond}; s.depth = deep, s.perspective = true, draws(s);
    // (an M1 cuts such a triangle where it leaves the range, and keeps what is past it a few last bits off 0 or 1, here it is
    // 0 or 1: so no test between two clamped depths, and the depths themselves are compared)
    s = Scene{"depth-clamped", here, "", "float4", beyond}; s.depth = deep, s.perspective = true, s.clampDepth = true, s.compare = MTLCompareFunctionAlways, s.copyDepth = true, draws(s);
    s = Scene{"depth-clamped-as-read", "return float4(in.position.z, 0, 0, 1);", "", "float4", beyond}; s.color = {"RGBA32Float"}, s.clampDepth = true, draws(s);
    s = Scene{"depth-clamped-to-a-range", here, "", "float4", beyond}; s.depth = deep, s.clampDepth = true, s.window[2] = s.window[3] = 240, s.window[4] = 0.25, s.window[5] = 0.5, draws(s);
    // (a plane that leans for each triangle, apart from the others')
    const auto two = "  o.position.z = 0.5f + (c[i].p[0] + 0.01f * float(i / 3)) * (0.05f + 0.01f * float(i / 3));\n";
    s = Scene{"depth-bias", here, "", "float4", two}; s.depth = deep, s.bias[0] = 200000, draws(s);
    s = Scene{"depth-bias-slope", here, "", "float4", two}; s.depth = deep, s.bias[1] = -3, draws(s);
    s = Scene{"depth-bias-clamped", here, "", "float4", two}; s.depth = deep, s.bias[0] = 100, s.bias[1] = 40, s.bias[2] = 0.01f, draws(s);
    s = Scene{"depth-bias-clamped-below", here, "", "float4", two}; s.depth = deep, s.bias[1] = -40, s.bias[2] = -0.01f, draws(s);
    s = Scene{"front-turned", "return front ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1);"}; s.turned = true, draws(s);
    s = Scene{"cull-back-turned", here}; s.turned = true, s.cull = MTLCullModeBack, draws(s);
    s = Scene{"outlines", here}; s.outlined = true, s.share = 0.01, draws(s);
    s = Scene{"line-strip", here}; s.primitive = MTLPrimitiveTypeLineStrip, s.triangles = 30, s.share = 0.01, draws(s);
    s = Scene{"line-strip-restarts", here}; s.primitive = MTLPrimitiveTypeLineStrip, s.triangles = 30, s.indexed = s.restarts = true, s.share = 0.01, draws(s);
    s = Scene{"strip-restarts", "return front ? in.color : in.flat_;"}; s.primitive = MTLPrimitiveTypeTriangleStrip, s.triangles = 15, s.indexed = s.restarts = true, draws(s);
    s = Scene{"strip-restarts-wide", "return in.flat_;"}; s.primitive = MTLPrimitiveTypeTriangleStrip, s.triangles = 15, s.indexed = s.restarts = s.wide = true, draws(s);
    s = Scene{"first-vertex", "return in.flat_;"}; s.from = 30, s.instances = 2, s.triangles = 24, draws(s);
    s = Scene{"first-instance", "return in.flat_;"}; s.fromInstance = 2, s.instances = 3, s.triangles = 6, draws(s);
    s = Scene{"base-vertex", "return in.flat_;"}; s.indexed = true, s.triangles = 24, s.from = 36, draws(s);
    s = Scene{"indirect", "return in.flat_;"}; s.indirect = true, s.from = 6, s.fromInstance = 1, s.instances = 3, s.triangles = 10, draws(s);
    s = Scene{"indirect-indexed", "return in.flat_;"}; s.indirect = s.indexed = s.wide = true, s.fromInstance = 1, s.instances = 3, s.triangles = 10, draws(s);
    for (uint32_t mask : {8u, 5u, 2u}) {
        const std::string name = "channels-" + std::to_string(mask);
        s = Scene{name.c_str(), "return in.color;"}; s.channels = mask, draws(s);
        const std::string blended = name + "-blended";
        s = Scene{blended.c_str(), "return in.color;"}; s.channels = mask, s.blend[0] = 0, s.blend[2] = 4, s.blend[3] = 5, s.blend[4] = 1, s.blend[5] = 5, s.tolerance = 4, draws(s);
    }
    s = Scene{"counts", here}; s.counting = 2, s.depth = deep, draws(s);
    s = Scene{"counts-samples", here}; s.counting = 2, s.depth = deep, s.samples = 4, s.share = 0.02, s.tolerance = 3, draws(s);
    s = Scene{"counts-discards", "if (in.color.r < 0.5f) discard_fragment(); return in.color;"}; s.counting = 2, draws(s);
    s = Scene{"counts-at-all", here}; s.counting = 1, draws(s);
    // every operation and factor there is, into eight bits and into half floats
    for (int op = 0; op < 5; op++) {
        for (int f = 0; f < 15; f++) {
            const std::string name = "blend-" + std::to_string(op) + "-" + std::to_string(f);
            for (const char* into : {"RGBA8Unorm", "RGBA16Float"}) {
                s = Scene{name.c_str(), "return in.color;"}; s.color = {into}, s.triangles = 12, s.size = 64, s.tolerance = 4, s.share = 0.01;
                s.blend[0] = op, s.blend[1] = (op + 2) % 5, s.blend[2] = f, s.blend[3] = (f * 7 + 4) % 15, s.blend[4] = (f + 3) % 15, s.blend[5] = (f * 4 + 1) % 15;
                draws(s);
            }
        }
    }
    s = Scene{"many", "return in.color;"}; s.triangles = 2000, s.depth = MTLPixelFormatDepth32Float, s.share = 0.02, draws(s);
    s = Scene{"loop", "float4 c = 0; for (int i = 0; i < int(in.color.r * 20); i++) c += t.sample(s, in.uv + i * 0.01f) * 0.05f; return c;"}; s.tolerance = 4, s.share = 0.02, draws(s);
    s = Scene{"cut", "return in.color;", "", "float4", "  if (i % 3 == 2) o.position.y = 0;\n"}, draws(s);
    s = Scene{"half", "half4 h = half4(in.color); return float4(h * h.wzyx + half4(0.1h));"}, draws(s);
}

// a pass that clears and draws nothing, to colours no format holds as they are: to the bit, but for a last one of sRGB's curve
void clears() {
    std::mt19937 rng(7);
    const double odd[][4] = {{NAN, INFINITY, -INFINITY, 1e300}, {-1e300, NAN, 1e12, -1e12},  {300, -300, 70000, -70000},   {2.5, 2.999, 3.5, -0.5},
                             {-1.5, -2.5, 0.9999, 1.0001},      {0.1, 0.2, 0.3, 0.4},        {127.5, 128, -128.5, -129},   {65504, 65519, 65520, 64000},
                             {4294967295.0, 4294967296.0, 2147483647.0, 2147483648.0},       {-2147483648.0, -2147483649.0, 16777217, 0.5}, {-0.1, -0.9, -1, -0.0}};
    for (const Format& f : kFormats) {
        const std::string name = std::string("clear-") + f.name;
        if (!wanted(name.c_str()) || strcmp(f.name, "RGB9E5Float") == 0 || strstr(f.name, "XR") != nullptr) continue;   // (one is no target here, the others are kept as something else)
        size_t wrong = 0;
        std::string first;
        for (const auto& c : odd) {
            const Image t = image(f, MTLTextureType2D, 16, 16, 1, 1, rng, false, 1, true);
            if (t.ours == nullptr) { refused(name.c_str(), "texture"); break; }
            MTLRenderPassDescriptor* rd = [MTLRenderPassDescriptor renderPassDescriptor];
            rd.colorAttachments[0].texture = t.metal, rd.colorAttachments[0].loadAction = MTLLoadActionClear, rd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rd.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
            id<MTLCommandBuffer> cb = [gMetalQueue commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:rd] endEncoding], [cb commit], [cb waitUntilCompleted];
            arcturus_engine_render_pass pass{};
            pass.color0 = t.ours, pass.load_action = 2, pass.store_action = 1;
            memcpy(pass.clear_color, c, sizeof c);
            arcturus_engine_cb* mine = arcturus_engine_cb_new(gQueue);
            if (arcturus_engine_cb_clear(mine, &pass) != 0) { refused(name.c_str(), "clear"); break; }
            arcturus_engine_cb_commit(mine, nullptr, nullptr), arcturus_engine_cb_wait(mine);
            uint8_t a[16 * 16 * 16] = {}, b[16 * 16 * 16] = {};
            [t.metal getBytes:a bytesPerRow:16 * f.bytes fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
            arcturus_engine_texture_read(t.ours, 0, 0, 16, 16, b, 16 * f.bytes);
            if (f.format == MTLPixelFormatRG11B10Float) {   // (what is no number may be any such)
                for (uint32_t i = 0; i < 1024; i += 4) {
                    for (uint8_t* p : {a + i, b + i}) {
                        uint32_t v;
                        memcpy(&v, p, 4);
                        for (uint32_t field : {0x7ffu, 0x7ffu << 11, 0x3ffu << 22}) {
                            const uint32_t least = field & (0u - field), all = field / least, exponent = all == 0x3ff ? 0x3e0u : 0x7c0u, is = (v & field) / least;
                            if (is > exponent) v |= field;
                        }
                        memcpy(p, &v, 4);
                    }
                }
            }
            const bool curve = strstr(f.name, "sRGB") != nullptr;
            bool same = true;
            for (uint32_t i = 0; i < 256 * f.bytes; i++) same = same && std::abs(a[i] - b[i]) <= curve;
            if (same) continue;
            if (wrong++ < 3) {
                char text[200];
                uint32_t x[4], y[4];
                memcpy(x, a, 16), memcpy(y, b, 16);
                snprintf(text, sizeof text, " (%g %g %g %g) Metal %08x %08x %08x %08x, here %08x %08x %08x %08x", c[0], c[1], c[2], c[3], x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
                first += text;
            }
        }
        result(name.c_str(), wrong, std::size(odd), first);
    }
}

// --- how fast it is: full-screen layers of a phone's screen, as a home screen is made of them ----------------------------------

void speed() {
    const uint32_t W = 1080, H = 2400;
    struct Case { const char *name, *body; bool blend, halves = false; int tests = 0; bool leans = false; } cases[] = {   // (TESTS: a depth test, and a stencil's with it; LEANS: seen in perspective)
        {"one colour", "return u;", false},
        {"a colour blended", "return u;", true},
        {"a gradient", "return in.color;", false},
        {"an image", "return t.sample(s, in.uv);", false},
        {"an image tinted and blended", "float4 c = t.sample(s, in.uv); return c * u;", true},
        {"an image with round corners", "float2 q = abs(in.position.xy - float2(540, 1200)) - float2(500, 1160); float d = length(max(q, 0.0f)) - 40; return t.sample(s, in.uv) * saturate(0.5f - d);", true},
        {"nine samples", "float4 c = 0; for (int y = -1; y < 2; y++) for (int x = -1; x < 2; x++) c += t.sample(s, in.uv + float2(x, y) * 0.002f); return c / 9;", false},
        {"a half-float layer", "return in.color;", false, true},
        {"a half-float layer blended", "return in.color * u;", true, true},
        {"nine samples in half floats", "float4 c = 0; for (int y = -1; y < 2; y++) for (int x = -1; x < 2; x++) c += t.sample(s, in.uv + float2(x, y) * 0.002f); return c / 9;", false, true},
        {"a gradient, depth tested", "return in.color;", false, false, 1},
        {"a gradient, stencil too", "return in.color;", false, false, 2},
        {"a gradient in perspective", "return in.color;", false, false, 0, true},
        {"an image in perspective, by its slope", "return t.sample(s, in.uv + dfdx(in.uv)) * in.color;", false, false, 0, true},
    };
    std::mt19937 rng(1);
    const Image t = image(formatNamed("BGRA8Unorm"), MTLTextureType2D, W, H, 1, 1, rng);
    const Image into = image(formatNamed("BGRA8Unorm"), MTLTextureType2D, W, H, 1, 1, rng, false, 1, true);
    const Image halfT = image(formatNamed("RGBA16Float"), MTLTextureType2D, W, H, 1, 1, rng), halfInto = image(formatNamed("RGBA16Float"), MTLTextureType2D, W, H, 1, 1, rng, false, 1, true);
    arcturus_engine_sampler_desc od{};
    od.min_filter = od.mag_filter = 1, od.normalized_coordinates = 1, od.lod_max_clamp = 1000, od.max_anisotropy = 1;
    arcturus_engine_sampler* os = arcturus_engine_sampler_new(gDevice, &od);
    const float uniform[4] = {0.25f, 0.5f, 0.75f, 0.6f};
    Both ub(uniform, 16);
    for (const Case& c : cases) {
        if (getenv("CASE") != nullptr && strcmp(getenv("CASE"), c.name) != 0) continue;
        id<MTLLibrary> l = library(std::string("struct In { float4 position [[position]]; float4 color; float2 uv; };\n"
            "vertex In v(uint i [[vertex_id]]) { float2 p = float2(i & 1, i >> 1); In o; o.position = float4(p * 2 - 1, 0, 1); o.position.y = -o.position.y; o.uv = p; o.color = float4(p, 0.5f, 1); " + std::string(c.leans ? "o.position *= 1 + i * 0.5f; " : "") + "return o; }\n"
            "fragment float4 f(In in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float4 &u [[buffer(0)]]) { ") + c.body + " }", c.name);
        NSData *va = airOf([l newFunctionWithName:@"v"]), *fa = airOf([l newFunctionWithName:@"f"]);
        arcturus_engine_program* p = arcturus_engine_program_new_bitcode(va.bytes, va.length, fa.bytes, fa.length, c.halves ? 115 : 80);
        if (p == nullptr) { refused(c.name, "program"); continue; }
        if (c.blend) arcturus_engine_program_set_blend(p, 1, 0, 0, 1, 5, 1, 5, 15);
        arcturus_engine_render_pass pass{};
        pass.color0 = (c.halves ? halfInto : into).ours, pass.load_action = 1, pass.store_action = 1;
        if (c.tests != 0) {
            pass.depth = arcturus_engine_texture_new(gDevice, 2, 260, W, H, 4);
            pass.depth_load_action = 2, pass.clear_depth = 1, pass.depth_state_set = 1, pass.depth_compare = 3, pass.depth_write = 1;
        }
        if (c.tests == 2) {
            pass.stencil = pass.depth, pass.stencil_load_action = 2, pass.clear_stencil = 1, pass.stencil_state_set = 1;
            pass.stencil_front = pass.stencil_back = {3, 0, 0, 3, 0xff, 0xff}, pass.stencil_front_reference = pass.stencil_back_reference = 1;
        }
        const arcturus_engine_viewport vp{0, 0, double(W), double(H), 0, 1};
        double best = 1e9;
        for (int round = 0; round < (getenv("ROUNDS") ? atoi(getenv("ROUNDS")) : 12); round++) {
            arcturus_engine_cb* cb = arcturus_engine_cb_new(gQueue);
            const uint64_t zero[1] = {0};
            if (arcturus_engine_cb_draw2(cb, p, &pass, &vp, nullptr, 4, 0, 4, 1, nullptr, nullptr, 0, &ub.ours, zero, 1, &(c.halves ? halfT : t).ours, 1, &os, 1) != 0) { refused(c.name, "draw"); break; }
            const CFAbsoluteTime from = CFAbsoluteTimeGetCurrent();
            arcturus_engine_cb_commit(cb, nullptr, nullptr);
            arcturus_engine_cb_wait(cb);
            best = std::min(best, CFAbsoluteTimeGetCurrent() - from);
            arcturus_engine_cb_free(cb);
        }
        std::printf("%-32s %6.2f ms a 1080 x 2400 layer\n", c.name, best * 1000);
    }
}
}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc > 1) gOnly = argv[1];
#ifdef ARCTURUS_ENGINE_RUST
        const char* through = getenv("ARCTURUS_ENGINE_THROUGH_SPIRV");
        arcturus::engine::vulkan::readBack(through != nullptr && *through == '1');
#endif
        gMetal = MTLCreateSystemDefaultDevice();
        gMetalQueue = [gMetal newCommandQueue];
#ifdef ARCTURUS_ENGINE_RUST
        if (arcturus::engine::vulkan::test::asked()) {
            std::string why;
            auto over = arcturus::engine::vulkan::test::openDevice(&why);
            if (over == nullptr) {
                std::printf("no device over Vulkan: %s\n", why.c_str());
                return 1;
            }
            gDevice = arcturus::engine::openOver(std::move(over));
            std::printf("by way of Vulkan, ");
        } else
#endif
        gDevice = arcturus_engine_open_processor();
        gQueue = arcturus_engine_queue_new(gDevice);
        std::mt19937 rng(42);
        const float special[] = {0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 2.0f, 1.5f, -1.5f, 2.5f, 100.0f, -0.25f, 1e-3f, 1000.0f, 3.0f};
        for (uint32_t i = 0; i < kThreads * 6; i++) {
            gFloats.push_back(rng() % 4 == 0 ? special[rng() % 14] : (float(rng() % 2000001) / 1000000.0f - 1.0f) * (rng() % 3 == 0 ? 100.0f : 8.0f));
            const uint32_t r = uint32_t(rng());
            gInts.push_back(rng() % 8 == 0 ? uint32_t(rng() % 4) * 0x7fffffffu + uint32_t(rng() % 3) : rng() % 3 == 0 ? r >> (rng() % 32) : r);
        }
        std::printf("against %s\n", gMetal.name.UTF8String);
        if (gOnly != nullptr && strcmp(gOnly, "--speed") == 0) return speed(), gFailed != 0;
        arithmetic();
        programs();
        textures();
        vertices();
        pictures();
        clears();
        std::printf("%d compared, %d differ\n", gRan, gFailed);
#ifdef ARCTURUS_ENGINE_RUST
        const auto spirv = arcturus::engine::vulkan::readSoFar();
        if (spirv.read != 0) std::printf("%u stages went through SPIR-V, %u refused\n", spirv.read, spirv.refused);
        if (const unsigned wrong = arcturus::engine::vulkan::test::complaints()) {
            std::printf("%u calls that Vulkan does not allow\n", wrong);
            gFailed++;
        }
#endif
    }
    return gFailed == 0 ? 0 : 1;
}

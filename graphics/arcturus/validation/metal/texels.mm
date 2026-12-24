// The processor's executor's texels (cpu::decodeTexels, encodeTexels; src/texel.hpp) against this Mac's own GPU: what a
// shader reads of random texels, and what a shader's write and a draw leave of random colours, all to be the same bits.
// macOS on Apple silicon only: `make compare-texels`. No compiler and no phone is needed for it.
//
// SPDX-License-Identifier: MIT
//
// Two things are held to a distance instead, the GPU being the coarser one: the sRGB formats, whose curve it has only nearly,
// and draws into the two formats of 5 bits a channel, whose colour it has rounded once before (a write's it has not).
#import <Metal/Metal.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "arcturus-engine/cpu.hpp"

using namespace arcturus::engine;
using cpu::kLanes;

namespace {
constexpr uint32_t kSide = 256, kTexels = kSide * kSide;

struct Format {
    const char* name;
    MTLPixelFormat metal;
    PixelFormat ours;
    uint32_t bytes;
    char kind;   // f, u or i: what a shader has it as
    bool srgb = false;
};
#define SAME(NAME, BYTES, KIND) {#NAME, MTLPixelFormat##NAME, PixelFormat::k##NAME, BYTES, KIND}
const Format kFormats[] = {
    SAME(A8Unorm, 1, 'f'), SAME(R8Unorm, 1, 'f'), SAME(RG8Unorm, 2, 'f'), SAME(RGBA8Unorm, 4, 'f'), SAME(BGRA8Unorm, 4, 'f'),
    {"RGBA8Unorm_sRGB", MTLPixelFormatRGBA8Unorm_sRGB, PixelFormat::kRGBA8UnormSrgb, 4, 'f', true},
    {"BGRA8Unorm_sRGB", MTLPixelFormatBGRA8Unorm_sRGB, PixelFormat::kBGRA8UnormSrgb, 4, 'f', true},
    SAME(R8Snorm, 1, 'f'), SAME(RG8Snorm, 2, 'f'), SAME(RGBA8Snorm, 4, 'f'),
    SAME(R16Unorm, 2, 'f'), SAME(RG16Unorm, 4, 'f'), SAME(RGBA16Unorm, 8, 'f'), SAME(R16Snorm, 2, 'f'), SAME(RG16Snorm, 4, 'f'), SAME(RGBA16Snorm, 8, 'f'),
    SAME(R16Float, 2, 'f'), SAME(RG16Float, 4, 'f'), SAME(RGBA16Float, 8, 'f'), SAME(R32Float, 4, 'f'), SAME(RG32Float, 8, 'f'), SAME(RGBA32Float, 16, 'f'),
    SAME(B5G6R5Unorm, 2, 'f'), SAME(BGR5A1Unorm, 2, 'f'), SAME(RG11B10Float, 4, 'f'), SAME(RGB10A2Unorm, 4, 'f'), SAME(BGR10A2Unorm, 4, 'f'),
    SAME(R8Uint, 1, 'u'), SAME(RGBA8Uint, 4, 'u'), SAME(R16Uint, 2, 'u'), SAME(RGBA16Uint, 8, 'u'), SAME(R32Uint, 4, 'u'), SAME(RGBA32Uint, 16, 'u'),
    SAME(R8Sint, 1, 'i'), SAME(RGBA8Sint, 4, 'i'), SAME(R16Sint, 2, 'i'), SAME(RGBA16Sint, 8, 'i'), SAME(R32Sint, 4, 'i'), SAME(RGBA32Sint, 16, 'i'),
};

std::mt19937_64 gRandom(3);
float floatOf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
// a channel to write: values a format has, values halfway between two of them, anything small or large, and any bits at all
uint32_t channel(char kind) {
    const uint32_t any = uint32_t(gRandom() >> 11);
    if (kind != 'f') return gRandom() % 2 ? any : uint32_t(int32_t(any) >> (gRandom() % 32));
    float f = 0;
    switch (gRandom() % 6) {
    case 0: f = float(any % 100001) / 100000; break;
    case 1: f = float(any % 200001) / 100000 - 1; break;
    case 2: f = (float(any % 256) + 0.5f) / 255; break;
    case 3: f = (float(any % 1024) + 0.5f) / 1023; break;
    case 4: return any;
    default: f = std::ldexp(float(any % 4096) / 4096, int(gRandom() % 44) - 26) * (gRandom() % 2 ? 1.0f : -1.0f); break;
    }
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

enum Way { kRead, kWrite, kDraw };
const char* const kWays[] = {"read", "write", "draw"};

struct Mac {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLLibrary> library;

    bool make() {
        std::string s = "#include <metal_stdlib>\nusing namespace metal;\n"
                        "vertex float4 whole(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n";
        for (const auto& [type, k] : {std::pair<std::string, std::string>{"float", "f"}, {"uint", "u"}, {"int", "i"}}) {
            s += "kernel void read_" + k + "(texture2d<" + type + ", access::read> t [[texture(0)]], device " + type + "4* b [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { b[p.y * 256 + p.x] = t.read(p); }\n";
            s += "kernel void write_" + k + "(texture2d<" + type + ", access::write> t [[texture(0)]], device const " + type + "4* b [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { t.write(b[p.y * 256 + p.x], p); }\n";
            s += "fragment " + type + "4 draw_" + k + "(float4 p [[position]], device const " + type + "4* b [[buffer(0)]]) { return b[uint(p.y) * 256 + uint(p.x)]; }\n";
        }
        MTLCompileOptions* o = [MTLCompileOptions new];
        o.mathMode = MTLMathModeSafe;
        NSError* e = nil;
        library = [device newLibraryWithSource:@(s.c_str()) options:o error:&e];
        if (library == nil) std::printf("texels: Metal: %s\n", e.description.UTF8String);
        return library != nil;
    }
    // TEXELS as WAY has them, with COLOURS for the shader: what it read is put there, what it wrote in TEXELS
    void run(const Format& f, Way way, std::vector<uint8_t>& texels, std::vector<uint32_t>& colours) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.metal width:kSide height:kSide mipmapped:NO];
        d.usage = way == kRead ? MTLTextureUsageShaderRead : way == kWrite ? MTLTextureUsageShaderWrite : MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [device newTextureWithDescriptor:d];
        [t replaceRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0 withBytes:texels.data() bytesPerRow:kSide * f.bytes];
        id<MTLBuffer> b = [device newBufferWithBytes:colours.data() length:colours.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLFunction> shader = [library newFunctionWithName:[NSString stringWithFormat:@"%s_%c", kWays[way], f.kind]];
        id<MTLCommandBuffer> c = [queue commandBuffer];
        if (way == kDraw) {
            MTLRenderPipelineDescriptor* p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = [library newFunctionWithName:@"whole"];
            p.fragmentFunction = shader;
            p.colorAttachments[0].pixelFormat = f.metal;
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:pass];
            [e setRenderPipelineState:[device newRenderPipelineStateWithDescriptor:p error:nil]];
            [e setFragmentBuffer:b offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
        } else {
            id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
            [e setComputePipelineState:[device newComputePipelineStateWithFunction:shader error:nil]];
            [e setTexture:t atIndex:0];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(kSide, kSide, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e endEncoding];
        }
        [c commit];
        [c waitUntilCompleted];
        if (way == kRead) memcpy(colours.data(), b.contents, colours.size() * 4);
        else [t getBytes:texels.data() bytesPerRow:kSide * f.bytes fromRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0];
    }
};

// how far apart two channels read are, and how far two texels of a format with 8-bit channels
double apart(char kind, uint32_t a, uint32_t b) {
    if (a == b) return 0;
    if (kind != 'f') return 1;
    const float x = floatOf(a), y = floatOf(b);
    if (x != x && y != y) return 0;   // (which NaN it is may differ)
    const double d = std::fabs(double(x) - double(y));
    return d == d ? (d == 0 ? 0 : d) : 1;
}
}  // namespace

int main() {
    @autoreleasepool {
        Mac gpu;
        if (gpu.device == nil || ![gpu.device supportsFamily:MTLGPUFamilyApple2]) return std::printf("texels: no Apple GPU here; not run\n"), 0;
        if (!gpu.make()) return 1;
        int failed = 0;
        size_t compared = 0;
        for (const Format& f : kFormats) {
            for (Way way : {kRead, kWrite, kDraw}) {
                size_t differ = 0, near = 0;   // (NEAR: one step off, where that is let pass)
                double worst = 0;
                for (int round = 0; round < 6; round++) {
                    std::vector<uint8_t> texels(size_t(kTexels) * f.bytes);
                    for (uint8_t& b : texels) b = uint8_t(gRandom() >> 20);
                    if (f.bytes <= 2) for (uint32_t i = 0; i < kTexels; i++) memcpy(&texels[i * f.bytes], &i, f.bytes);   // (every one there is)
                    std::vector<uint32_t> colours(kTexels * 4);
                    if (way != kRead) for (uint32_t& c : colours) c = channel(f.kind);
                    std::vector<uint8_t> want = texels, got = texels;
                    std::vector<uint32_t> read = colours;
                    gpu.run(f, way, want, read);
                    for (uint32_t i = 0; i < kTexels; i += kLanes) {
                        uint64_t at[kLanes];
                        uint32_t v[4][kLanes];
                        for (uint32_t j = 0; j < kLanes; j++) {
                            at[j] = uint64_t(i + j) * f.bytes;
                            for (uint32_t k = 0; k < 4; k++) v[k][j] = colours[(i + j) * 4 + k];
                        }
                        if (way != kRead) {
                            cpu::encodeTexels(f.ours, got.data(), at, ~0u, v);
                            continue;
                        }
                        cpu::decodeTexels(f.ours, texels.data(), at, ~0u, v);
                        for (uint32_t j = 0; j < kLanes * 4; j++) {
                            const double d = apart(f.kind, v[j % 4][j / 4], read[i * 4 + j]);
                            differ += d != 0, worst = std::max(worst, d), compared++;
                        }
                    }
                    if (way == kRead) continue;
                    if (way == kDraw && f.bytes == 2 && (f.ours == PixelFormat::kB5G6R5Unorm || f.ours == PixelFormat::kBGR5A1Unorm)) {
                        for (uint32_t i = 0; i < kTexels; i += kLanes) {
                            uint64_t at[kLanes];
                            uint32_t a[4][kLanes], b[4][kLanes];
                            for (uint32_t j = 0; j < kLanes; j++) at[j] = uint64_t(i + j) * 2;
                            cpu::decodeTexels(f.ours, got.data(), at, ~0u, a);
                            cpu::decodeTexels(f.ours, want.data(), at, ~0u, b);
                            for (uint32_t j = 0; j < kLanes * 4; j++) {
                                const double steps = apart('f', a[j % 4][j / 4], b[j % 4][j / 4]) * (j % 4 == 3 ? 1 : 31);
                                differ += steps > 1.001, near += steps != 0, worst = std::max(worst, steps), compared++;
                            }
                        }
                        continue;
                    }
                    for (size_t i = 0; i < got.size(); i++) differ += got[i] != want[i], worst = std::max(worst, std::fabs(double(got[i]) - want[i])), compared++;
                }
                const bool good = f.srgb ? worst <= (way == kRead ? 1.3e-4 : 1) : differ == 0 && near <= kTexels / 8;   // (of six times kTexels * 4)
                if (!good) std::printf("FAIL %s %s: %zu differ, by up to %g\n", f.name, kWays[way], differ, worst);
                else if (f.srgb) std::printf("ok   %s %s: within %g\n", f.name, kWays[way], worst);
                failed += !good;
            }
        }
        std::printf("texels: %zu formats read, written and drawn into, %zu channels and bytes compared, %d failed\n", std::size(kFormats), compared, failed);
        return failed != 0;
    }
}

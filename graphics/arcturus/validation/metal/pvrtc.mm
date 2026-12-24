// The PVRTC decoder (src/pvrtc.cpp, and Rust's with RUST=1) against this Mac's own GPU, which reads the format itself:
// random blocks of every mode in every size, each channel of each texel to be the same number. macOS on Apple silicon only:
// `make compare-pvrtc`. No compiler and no phone is needed for it.
//
//   pvrtc            the comparison
//   pvrtc --sums     the sums of what the GPU read of the blocks validation/texture_test.cpp makes, which it holds
//
// SPDX-License-Identifier: MIT
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // (Metal would rather have ASTC)
#import <Metal/Metal.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../../src/pvrtc.hpp"
#include "../pvrtc_blocks.hpp"
#include "arcturus-engine/texture.hpp"

using namespace arcturus::engine;

namespace {
id<MTLDevice> gMetal;
id<MTLCommandQueue> gQueue;
id<MTLComputePipelineState> gRead;

// what a shader reads of BLOCKS as a SIZE x SIZE texture, in 255ths; empty where one of them is no whole number
std::vector<uint8_t> gpuReads(const std::vector<uint8_t>& blocks, uint32_t size, MTLPixelFormat format) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size height:size mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [gMetal newTextureWithDescriptor:d];
    [t replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0 withBytes:blocks.data() bytesPerRow:0];
    id<MTLBuffer> out = [gMetal newBufferWithLength:size * size * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> c = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
    [e setComputePipelineState:gRead];
    [e setTexture:t atIndex:0];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(size, size, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [c commit];
    [c waitUntilCompleted];
    std::vector<uint8_t> texels(size_t(size) * size * 4);
    const float* f = static_cast<const float*>(out.contents);
    for (size_t i = 0; i < texels.size(); i++) {
        const double v = f[i] * 255.0;
        if (std::fabs(v - std::lround(v)) > 1e-3) return {};
        texels[i] = uint8_t(std::lround(v));
    }
    return texels;
}
}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        gMetal = MTLCreateSystemDefaultDevice();
        if (gMetal == nil || ![gMetal supportsFamily:MTLGPUFamilyApple2]) return std::printf("pvrtc: no GPU here that reads PVRTC; not run\n"), 0;
        gQueue = [gMetal newCommandQueue];
        NSError* error = nil;
        id<MTLLibrary> l = [gMetal newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                                         "kernel void texels(texture2d<float, access::read> t [[texture(0)]], device float4* out [[buffer(0)]],\n"
                                                         "                   uint2 at [[thread_position_in_grid]]) { out[at.y * t.get_width() + at.x] = t.read(at); }"
                                               options:nil error:&error];
        gRead = [gMetal newComputePipelineStateWithFunction:[l newFunctionWithName:@"texels"] error:&error];
        if (gRead == nil) return std::printf("pvrtc: Metal: %s\n", error.description.UTF8String), 1;
        if (argc > 1 && strcmp(argv[1], "--sums") == 0) {
            for (uint32_t bpp : {4u, 2u}) {
                const auto t = gpuReads(pvrtcTestBlocks(64, bpp), 64, bpp == 4 ? MTLPixelFormatPVRTC_RGBA_4BPP : MTLPixelFormatPVRTC_RGBA_2BPP);
                std::printf("%u bits: %#llx\n", bpp, (unsigned long long)pvrtcTestSum(t));
            }
            return 0;
        }
        std::mt19937 random(1);
        int failed = 0;
        for (bool alpha : {true, false}) {
            for (uint32_t bpp : {4u, 2u}) {
                size_t channels = 0, differ = 0;
                for (uint32_t size = 1; size <= 256; size *= 2) {
                    for (int round = 0; round < 30; round++) {
                        std::vector<uint8_t> blocks(pvrtcBytes(size, size, bpp));
                        for (uint8_t& b : blocks) b = uint8_t(random());
                        // (a third of them with every block of the kind that is read from its neighbours)
                        for (size_t i = 4; round % 3 == 1 && i < blocks.size(); i += 8) blocks[i] |= 1;
                        const MTLPixelFormat format = alpha ? (bpp == 4 ? MTLPixelFormatPVRTC_RGBA_4BPP : MTLPixelFormatPVRTC_RGBA_2BPP)
                                                            : (bpp == 4 ? MTLPixelFormatPVRTC_RGB_4BPP : MTLPixelFormatPVRTC_RGB_2BPP);
                        const std::vector<uint8_t> want = gpuReads(blocks, size, format);
                        std::vector<uint8_t> got(size_t(size) * size * 4);
                        decodePvrtc(blocks.data(), size, size, bpp, got.data());
                        for (size_t i = 0; i < got.size(); i++) {
                            if (!alpha && i % 4 == 3) got[i] = 255;   // (Texture::replacePvrtc)
                            channels++, differ += want.empty() || got[i] != want[i];
                        }
                    }
                }
                std::printf("%s PVRTC_%s_%uBPP: %zu of %zu channels differ\n", differ != 0 ? "FAIL" : "ok  ", alpha ? "RGBA" : "RGB", bpp, differ, channels);
                failed += differ != 0;
            }
        }
        return failed != 0;
    }
}

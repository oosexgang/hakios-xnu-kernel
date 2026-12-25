// A stage as SPIR-V: what a Vulkan driver is given for a Metal shader.
//
// SPDX-License-Identifier: MIT
//
// The road is Metal's bitcode, NIR (compiler/), the processor's program (cpu/compile.cpp), and from there SPIR-V
// (rust/src/to_spirv.rs, which says how the bindings are numbered). The program is the common language because it is
// small, flat and verified, and because it can be run here: a module read back and run has to give what the program gives.
// In a build without RUST=1 every stage is refused.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/kernel.hpp"

namespace arcturus::engine::vulkan {

struct ShaderTexture {
    uint8_t dim, array, element;   // KernelTexture's
    uint8_t format;                // a storage image's, by SPIR-V's numbers; 0: whatever is bound; and kTurned
};
constexpr uint8_t kTurned = 0x80;  // it is BGRA, seen as RGBA: red and blue change places in the shader
enum ShaderStage : uint32_t { kVertex, kFragment, kKernel };
// what the device has beyond Vulkan 1.1 (and kPoints: the vertices are drawn as points)
enum DeviceHas : uint32_t { kHasDemote = 1, kHasStencilExport = 2, kHasLayerFromVertex = 4, kPoints = 8 };

// what a stage is made for beside its program (to_spirv.rs: Options)
struct ShaderOptions {
    uint32_t stage = kKernel;
    uint32_t set = 0;                  // the first of its two descriptor sets
    uint32_t local[3] = {1, 1, 1};     // a kernel's threadgroup, which specialisation constants 0 to 2 may change
    uint32_t sharedBytes = 0;
    uint32_t flat = 0;                 // a vertex stage's locations the fragment stage does not interpolate
    uint32_t attributes[2] = {};       // KernelElement, 2 bits an attribute
    uint32_t colors = 0;               // and 2 bits a colour attachment
    uint32_t samples = 1;
    uint32_t texels = 0;               // the samplers whose coordinates are not normalized
    uint32_t has = 0;                  // DeviceHas
    uint32_t alpha = 0;                // a bit for each colour attachment that is an alpha alone, kept in a texture's red
    uint32_t moved[2] = {};            // constant and device buffers bound some words early: how many is in the push
    uint32_t push = 0;                 // constants from this one on, a word each in the order of their numbers
    ShaderTexture textures[kMaxTextureSlots] = {};
};
static_assert(sizeof(ShaderOptions) == 196, "rust/src/to_spirv.rs");

enum ShaderNeeds : uint32_t {
    kNeedsNarrow = 1, kNeedsDrawParameters = 2, kNeedsDualSource = 4, kNeedsPerSample = 8, kNeedsClipDistance = 16, kNeedsAnyFormatRead = 32,
    kNeedsAnyFormatWritten = 64, kNeedsGeometry = 128, kNeedsCubeArray = 256, kNeedsStores = 512, kNeedsMoreFormats = 1024,
    // SIMD-groups in a draw's stages; kNeedsNarrow is of 32 lanes at the most, in kernels; and the operations, VkSubgroupFeatureFlags
    kNeedsGroupsInFragment = 2048, kNeedsGroupsInVertex = 4096, kNeedsNarrowInDraws = 8192, kNeedsGroupOperations = 0xffu << 16,
};
// what a module uses, a bit for each number (to_spirv.rs: Interface)
struct ShaderUses {
    uint32_t uniform, constant;        // constant buffers, bound as uniform and as storage ones
    uint32_t device, written;          // device buffers, and those of them written
    uint32_t sampled, images, stored;  // textures sampled, as storage images, and those of these written
    uint32_t samplers, inputs;         // and colour attachments read back
    uint32_t attributes, varyings, flat, colors;
    uint32_t needs;                    // ShaderNeeds
};
static_assert(sizeof(ShaderUses) == 56, "rust/src/to_spirv.rs");
// the bindings: buffers in the first set, the rest in the second
constexpr uint32_t kDeviceBuffers = 32, kStorageImages = 32, kSamplers = 64, kInputAttachments = 96;

// K's own part of the options: its textures, memory and threadgroup
ShaderOptions optionsOf(const Kernel& k, ShaderStage stage);
// K, compiled for the processor, as SPIR-V. False with *WHY where it is not served
bool toSpirv(const Kernel& k, const ShaderOptions& options, std::vector<uint32_t>* spirv, ShaderUses* uses, std::string* why);

}  // namespace arcturus::engine::vulkan

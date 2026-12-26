// SPIR-V made here, read back by Mesa and run on the processor again: `make test MESA=1 RUST=1`, and with
// ARCTURUS_ENGINE_THROUGH_SPIRV=1 every shader `make compare` runs goes this way too.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"
#include "vulkan/shader.hpp"

namespace arcturus::engine::vulkan {
// from here on every stage compiled for the processor is what its SPIR-V says, not what its NIR said
void readBack(bool on);
// how many were, and how many of them were refused by the translator (and stayed as they were)
struct ReadBack { unsigned read, refused; };
ReadBack readSoFar();

// SPIRV as a stage the processor runs, for the driver of tests/vulkan: a buffer or a texture is the number the translator took
// it for, the push constants constant buffer kPushBlock. LOCAL: a kernel's threadgroup. No words: a fragment stage that does
// nothing. nullptr with *WHY
constexpr uint32_t kPushBlock = 31;
std::shared_ptr<CompiledStage> compileSpirv(const std::vector<uint32_t>& spirv, ShaderStage stage, const uint32_t local[3], uint32_t samples, uint32_t lanes, std::string* why);
}  // namespace arcturus::engine::vulkan

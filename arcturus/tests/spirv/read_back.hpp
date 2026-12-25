// SPIR-V made here, read back by Mesa and run on the processor again: `make test MESA=1 RUST=1`, and with
// ARCTURUS_ENGINE_THROUGH_SPIRV=1 every shader `make compare` runs goes this way too.
//
// SPDX-License-Identifier: MIT
#pragma once

namespace arcturus::engine::vulkan {
// from here on every stage compiled for the processor is what its SPIR-V says, not what its NIR said
void readBack(bool on);
// how many were, and how many of them were refused by the translator (and stayed as they were)
struct ReadBack { unsigned read, refused; };
ReadBack readSoFar();
}  // namespace arcturus::engine::vulkan

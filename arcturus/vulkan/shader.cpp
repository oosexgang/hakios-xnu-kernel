// SPDX-License-Identifier: MIT
#include "vulkan/shader.hpp"

#include "core/core_rs.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine::vulkan {

using refusal::refuse;

ShaderOptions optionsOf(const Kernel& k, ShaderStage stage) {
    ShaderOptions o;
    o.stage = stage;
    o.sharedBytes = k.sharedSize;
    for (uint32_t i = 0; i < 3; i++) o.local[i] = k.localSize[i];
    for (uint32_t n = 0; n < kMaxTextureSlots; n++) o.textures[n] = {k.textures[n].dim, k.textures[n].isArray, k.textures[n].element, 0};
    return o;
}

#ifdef ARCTURUS_ENGINE_RUST
namespace {
std::string whyOf(uint32_t refusal, uint32_t at) {
    const std::string there = " at " + std::to_string(at);
    switch (refusal) {
    case 1: return "no program for the processor: word " + std::to_string(at);
    case 3: return "an instruction another kind of stage has" + there;
    case 4: return "a texture's offset that is not a constant" + there;
    case 5: return "location " + std::to_string(at) + " interpolated in two ways";
    case 6: return "something this device does not do" + there;
    case 7: return "more than a module holds";
    default: return "refusal " + std::to_string(refusal);
    }
}
}  // namespace

bool toSpirv(const Kernel& k, const ShaderOptions& options, std::vector<uint32_t>* spirv, ShaderUses* uses, std::string* why) {
    const std::string name = std::string(k.name ? k.name : "a stage") + " as SPIR-V: ";
    size_t slots = 0, constants = 0;
    if (!arcturus_rs_spirv_room(k.words, k.numWords, &slots, &constants)) return refuse(why, name + "no program for the processor");
    std::vector<uint32_t> slotRoom(slots * ARCTURUS_RS_SPIRV_SLOT / 4), constantRoom(constants * ARCTURUS_RS_SPIRV_CONSTANT / 4);
    // (a guess that is right for most: the length of one that did not fit is known then)
    spirv->resize(size_t(k.numWords) * 6 + 1024);
    for (;;) {
        const arcturus_rs_spirv_memory room{slotRoom.data(), constantRoom.data(), spirv->data(), slots, constants, spirv->size()};
        size_t length = 0;
        uint32_t at = 0;
        const uint32_t refused = arcturus_rs_spirv(k.words, k.numWords, &options, &room, &length, uses, &at);
        if (refused != 0) return refuse(why, name + whyOf(refused, at));
        const bool fits = length <= spirv->size();
        spirv->resize(length);
        if (fits) return true;
    }
}
#else
bool toSpirv(const Kernel&, const ShaderOptions&, std::vector<uint32_t>*, ShaderUses*, std::string* why) {
    return refuse(why, "SPIR-V is written by the parts in Rust, which this build has not (RUST=1)");
}
#endif

}  // namespace arcturus::engine::vulkan

// Who runs the work of this process: what a function is compiled for, and what a command buffer is made into.
//
// SPDX-License-Identifier: MIT
//
// The engine above this is the same for every device. An executor is what differs (cpu.hpp has the list): a GPU of a kind
// the engine can drive, or this device's own processor, which every device has. A process has one at a time: the device it
// opened last (arcturus_engine_open and the others set it), and before any is opened the Adreno the engine began with.
#pragma once

#include <cstdint>

// Mesa's compiler and layouts for Adreno are linked in beside its front end and NIR, unless the build says it has none
// (ARCTURUS_ENGINE_NO_ADRENO: a Mesa built with no freedreno in it)
#if defined(ARCTURUS_ENGINE_MESA) && !defined(ARCTURUS_ENGINE_NO_ADRENO)
#define ARCTURUS_ENGINE_ADRENO 1
#endif

namespace arcturus::engine {

enum class Executor : uint32_t {
    kAdreno = 0,      // ir3 machine code and PM4 packets, for CHIP
    kProcessor = 1,   // the processor's own programs (cpu.hpp); CHIP is 0
};
struct Target {
    Executor executor;
    uint32_t chip;
    bool operator==(const Target& o) const { return executor == o.executor && chip == o.chip; }
    bool operator!=(const Target& o) const { return !(*this == o); }
};
Target target();
void setTarget(const Target& t);
// an Adreno whose registers and tables (a6xx.hpp) are those this engine writes: the a6xx_gen4 single-cluster parts
bool adrenoServed(uint32_t chip);

}  // namespace arcturus::engine

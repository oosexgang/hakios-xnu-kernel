// Between compiler.cpp, which is the same for every executor, and the compilers of each (adreno/compile.cpp,
// cpu/compile.cpp): the NIR on its way through, and what an executor is asked for. Mesa's types are in it, so it lies beside
// the sources and not with the engine's headers.
//
// SPDX-License-Identifier: MIT
#pragma once

#ifdef ARCTURUS_ENGINE_MESA

#include <memory>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"
#include "core/target.hpp"
// Mesa's headers carry their own C++ guards (and templates behind them: no extern "C" around these) and are not clean
// under -Wextra, so the Makefile hands them in as system headers (tools/compiler.mk)
#include "nir.h"
#include "nir_air.h"
#include "util/ralloc.h"
#include "core/refusal.hpp"

namespace arcturus::engine {

// --- the road from bitcode to machine code, shared by compileAir and compileStage ------------------------------------------
// The front end's output and everything an executor's compiler built on it, freed together when the compile is over (the
// Kernel and the Stage copy what they keep: the words, the immediates, the tables).
struct Translation {
    void* mem = nullptr;                  // ralloc context: the function constants, the NIR, the front end's info
    nir_shader* nir = nullptr;
    air_shader_info info{};
    std::shared_ptr<void> made;           // what the executor's compiler made of it (its own type), gone before MEM
    uint8_t fbTargets[kMaxTextureSlots] = {};   // the slots a framebuffer fetch was made a texture read of: n + 1 where colour attachment n is read
    bool fbOwn[kMaxTextureSlots] = {};          // ...of those, the ones whose value reaches attachment n's own output alone (ownFetch)
    bool unevenGrid = false;              // compileAir's UNEVEN_GRID
    uint32_t fbSamples = 1;               // the samples of the targets those slots read (compileStage's FB_SAMPLES)
    Translation() = default;
    Translation(const Translation&) = delete;
    Translation& operator=(const Translation&) = delete;
    ~Translation() {
        made.reset();
        if (mem != nullptr) ralloc_free(mem);
    }
    const char* name() const { return nir != nullptr && nir->info.name ? nir->info.name : "the function"; }
};

// what a CompiledKernel and a CompiledStage both own around their Kernel
struct KernelHome {
    Kernel& k;
    std::vector<uint32_t>& words;
    std::vector<uint32_t>& immediates;
    std::vector<Resource>& resources;
    std::string& name;
    std::string& listing;
};

// the class of each output's declared type (compiler.cpp: walkOutputClasses), by gl_varying_slot or gl_frag_result
constexpr uint32_t kOutputLocations = 96;
struct OutputClasses {
    uint8_t cls[kOutputLocations] = {};
    bool known[kOutputLocations] = {};
};

// an executor's compiler: one object for the process, called from several threads at once
class Backend {
public:
    virtual ~Backend() = default;
    // what the front end is told of the executor, for this thread; nullptr with *WHY when there is no compiler for it
    virtual const nir_shader_compiler_options* options(std::string* why) = 0;
    // T's NIR to machine code (T.made). GRAPHICS: a stage of a draw, not a kernel
    virtual bool compile(Translation& t, bool graphics, std::string* why) = 0;
    // the Kernel (and the vectors it points into) and the rest of the Stage, from what compile made
    virtual bool fillKernel(Translation& t, const KernelHome& out, uint32_t highestSampler, std::string* why) = 0;
    virtual bool fillStage(Translation& t, const OutputClasses& classes, Stage& s, std::string* why) = 0;
    // whether a fragment stage's device buffers follow the vertex stage's in one table (compileStage's iboBase)
    virtual bool oneBufferTable() const = 0;
    // another way to compile, for a stage that came out needing private memory: true once when this thread is put to it
    virtual bool thrifty(bool on) = 0;
    // a second opinion of the link of V and F; false with the disagreement in *DIFFERS
    virtual bool linked(const Stage& v, const Stage& f, const Linkage& l, std::string* differs) = 0;
};
Backend* adrenoBackend();      // adreno/compile.cpp
Backend* processorBackend();   // cpu/compile.cpp
Backend* backend();            // target()'s
namespace cpu {
// A test's: what a stage compiled for the processor, its tables filled, is made of once more: another NIR in the same
// numbers (tests/spirv/read_back.cpp). Null: there is none; a null answer refuses the stage
using SecondWay = nir_shader* (*)(gl_shader_stage stage, const Kernel& k, const nir_shader_compiler_options* options, std::string* why);
SecondWay& secondWay();
}  // namespace cpu

using refusal::refuse;

// compiler.cpp's, which the executors' compilers use too
// the resources as the front end declared them, with the instructions' shape beside each (out.k.textures), and the name
bool declareResources(const Translation& t, const KernelHome& out, std::string* why);
// which of K's device buffer slots no argument declares (Kernel::ssboUndeclared), numSsbos given
void markUndeclared(const Translation& t, Kernel& k);
// whether listings are wanted (ARCTURUS_ENGINE_LISTING=0: none)
bool listingsWanted();
// ARCTURUS_ENGINE_PHASES=1: each phase of a stage's compile timed, on standard error
void phase(const char* what);

}  // namespace arcturus::engine
#endif

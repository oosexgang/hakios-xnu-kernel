#include "arcturus-engine/compiler.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ARCTURUS_ENGINE_MESA
// Mesa's headers carry their own C++ guards (and templates behind them: no extern "C" around these) and are not clean
// under -Wextra, so the Makefile hands them in as system headers (tools/compiler.mk)
#include "nir.h"
#include "nir_air.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "common/freedreno_dev_info.h"
#include "util/ralloc.h"
#include "arcturus-engine/a6xx.hpp"
#endif

namespace arcturus::engine {

namespace {
thread_local std::vector<LinkedFunction> tLinked;   // LinkedScope's
}

void (*stageLookedUp)() = nullptr;

LinkedScope::LinkedScope(std::vector<LinkedFunction> functions) : saved_(std::move(tLinked)) { tLinked = std::move(functions); }
LinkedScope::~LinkedScope() { tLinked = std::move(saved_); }
thread_local const KernelStageInput* tStageIn = nullptr;   // StageInScope's

#ifdef ARCTURUS_ENGINE_MESA
bool guessStageInput(const void* bitcode, size_t size, uint32_t firstBuffer, KernelStageInput* out) {
    static const struct { const char* name; uint32_t format, bytes; } kTypes[] = {
        {"float", 28, 4}, {"float2", 29, 8}, {"float3", 30, 12}, {"float4", 31, 16}, {"half", 53, 2}, {"half2", 25, 4},
        {"half3", 26, 6}, {"half4", 27, 8}, {"int", 32, 4}, {"int2", 33, 8}, {"int3", 34, 12}, {"int4", 35, 16},
        {"uint", 36, 4}, {"uint2", 37, 8}, {"uint3", 38, 12}, {"uint4", 39, 16}, {"uchar4", 3, 4}, {"char4", 6, 4},
        {"ushort2", 13, 4}, {"ushort4", 15, 8}, {"short2", 16, 4}, {"short4", 18, 8}, {"uchar", 45, 1}, {"ushort", 49, 2},
    };
    void* mem = ralloc_context(nullptr);
    unsigned locations[31];
    const char* types[31];
    const int n = air_module_stage_in(mem, bitcode, size, locations, types, 31);
    out->attributes.clear();
    out->layouts.clear();
    for (int i = 0; i < n && i < 31; i++) {
        const char* t = types[i];
        if (std::strncmp(t, "packed_", 7) == 0) t += 7;
        uint32_t format = 31, bytes = 16;
        for (const auto& k : kTypes)
            if (std::strcmp(k.name, t) == 0) format = k.format, bytes = k.bytes;
        const uint32_t buffer = firstBuffer - uint32_t(i);
        out->attributes.push_back(KernelStageInput::Attribute{locations[i], format, 0, buffer});
        out->layouts.push_back(KernelStageInput::Layout{buffer, bytes, 5, 1});
    }
    ralloc_free(mem);
    return n > 0;
}
#else
bool guessStageInput(const void*, size_t, uint32_t, KernelStageInput*) { return false; }
#endif
StageInScope::StageInScope(const KernelStageInput* input) : saved_(tStageIn) { tStageIn = input; }
StageInScope::~StageInScope() { tStageIn = saved_; }

#ifndef ARCTURUS_ENGINE_MESA

bool hasCompiler() { return false; }

std::unique_ptr<CompiledKernel> compileAir(const void*, size_t, std::string* why, const FunctionConstants&) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}

std::unique_ptr<CompiledStage> compileStage(const void*, size_t, std::string* why, const FunctionConstants&, uint32_t, const KnownBuffer*, uint32_t) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}

std::unique_ptr<CompiledStage> compileStageCached(const void*, size_t, const FunctionConstants&, uint32_t, const KnownBuffer*, uint32_t) { return nullptr; }

const char* compilerBuild() { return "none"; }
uint32_t stageCacheGen() { return 0; }

std::unique_ptr<CompiledProgram> linkProgram(std::shared_ptr<CompiledStage>, std::shared_ptr<CompiledStage>, PixelFormat, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return nullptr;
}

bool functionReflection(const void*, size_t, std::string*, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return false;
}
bool argumentBufferLayout(const void*, size_t, uint32_t, std::vector<std::pair<uint32_t, uint32_t>>*, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return false;
}

bool knownBufferControlBytes(const void*, size_t, const FunctionConstants&, uint32_t, size_t, std::vector<uint8_t>*, std::string* why) {
    *why = "no compiler in this build: it is linked in with MESA_BUILD= (tools/compiler.mk), and was not";
    return false;
}

std::string stageCacheFileName(const void*, size_t, const FunctionConstants&, uint32_t, const KnownBuffer*, uint32_t) { return {}; }

unsigned stageCachePrune() { return 0; }   // (no compiler, no stages of its own: nothing to take away)

#else

namespace {

// A compiler for the chip, as the kernel names it (Mesa's table resolves 0x06030500 to the Adreno 7c+ Gen 3 row), one for
// each thread that compiles: ir3 keeps state in the compiler object (compileStage turns its preamble off and on again),
// and with one for the process and a lock around every compilation the window server's thread waited for whatever the
// specialising thread had begun -- 1 to 2.5 s an uber shader variant on the phone, 140 of them behind Settings, and a
// buffer took up to 5 s from made to committed (logs/064041-run.log). The front end keeps nothing between calls. What
// one thread compiles is what the same compilation alone makes: sweep -j compares them word for word.
struct ThreadCompiler {
    ir3_compiler* compiler = nullptr;
    ThreadCompiler() {
        fd_dev_id id{};
        id.gpu_id = 0;
        id.chip_id = a6xx::kChipId;
        // A framebuffer fetch (nir_texop_txf_ms_fb) through the FS's own texture table, at the slot after its last
        // texture, as turnip has it (tu_device.cc: -1): the zero default would make it a bindless read of descriptor
        // set 0, which this driver never binds
        ir3_compiler_options options{};
        options.bindless_fb_read_descriptor = -1;
        options.disable_cache = true;
        // the GLSL type cache, which ir3 uses for the driver UBOs' types (get_driver_ubo_type: a module's constant table
        // is read through one); a reference for each compiler, given back with it
        glsl_type_singleton_init_or_ref();
        compiler = ir3_compiler_create(nullptr, &id, fd_dev_info_raw(&id), &options);
    }
    ~ThreadCompiler() {
        if (compiler != nullptr) ir3_compiler_destroy(compiler);
        glsl_type_singleton_decref();
    }
};

ir3_compiler* theCompiler() {
    thread_local ThreadCompiler mine;   // (made at a thread's first compilation, gone with the thread)
    return mine.compiler;
}

bool refuse(std::string* why, const std::string& text) {
    *why = text;
    return false;
}

// KernelTextureDim from the NIR's sampler dimension; false, with the dimension's name, for the ones no Texture can be
// made of yet (a buffer texture, a rectangle, a multisampled or subpass image): the dispatch would otherwise bind a 2D
// texture to a txf_ms and read numbers neither right nor obviously wrong
bool textureDim(glsl_sampler_dim dim, uint8_t* out, const char** name) {
    switch (dim) {
    case GLSL_SAMPLER_DIM_1D: *out = kTexDim1D; return true;
    case GLSL_SAMPLER_DIM_2D: *out = kTexDim2D; return true;
    case GLSL_SAMPLER_DIM_3D: *out = kTexDim3D; return true;
    case GLSL_SAMPLER_DIM_CUBE: *out = kTexDimCube; return true;
    case GLSL_SAMPLER_DIM_RECT: *name = "a rectangle"; return false;
    case GLSL_SAMPLER_DIM_BUF: *name = "a texture buffer"; return false;
    case GLSL_SAMPLER_DIM_MS: *out = kTexDimMS; return true;   // texture2d_ms.read(coord, sample): a txf_ms, the sample in its own source
    default: *name = "of a dimension no texture here has"; return false;
    }
}

// The element class Apple DECLARED for a texture argument, read off air.arg_type_name ("texture2d<half, write>",
// "texture2d<uint, read>", "texture2d_array<ushort, sample>" ...): the scalar type between the first '<' and the next ','
// or '>'. False when the name has no such type (a sampler, a buffer, an unknown spelling).
bool declaredElement(const std::string& typeName, uint8_t* element) {
    size_t lt = typeName.find('<');
    if (lt == std::string::npos) return false;
    size_t b = lt + 1;
    while (b < typeName.size() && typeName[b] == ' ') b++;
    size_t e = b;
    while (e < typeName.size() && typeName[e] != ',' && typeName[e] != '>' && typeName[e] != ' ') e++;
    std::string t = typeName.substr(b, e - b);
    if (t == "half" || t == "float" || t == "bfloat") *element = kElemFloat;
    else if (t == "uint" || t == "ushort" || t == "uchar") *element = kElemUint;
    else if (t == "int" || t == "short" || t == "char") *element = kElemInt;
    else return false;
    return true;
}

uint8_t elementOf(nir_alu_type t) {
    switch (nir_alu_type_get_base_type(t)) {
    case nir_type_uint: return kElemUint;
    case nir_type_int: return kElemInt;
    default: return kElemFloat;
    }
}

// What the kernel's instructions do with each Metal texture and sampler index, read off the NIR the front end produced,
// before ir3 lowers and consumes it (ir3 clones it: ir3_context.c:68). This is the source of Kernel::textures,
// numTextureSlots and samplerMask (kernel.hpp says why ir3's own num_samp cannot be): a nir_tex_instr addresses
// texture_index through the texture table (Metal's [[texture(n)]], air_intrinsics.c:2536) and, for the ops that
// sample, sampler_index through the sampler table ([[sampler(m)]], :2537; a txf names 0 and reads no sampler:
// nir_tex_instr_need_sampler); an image intrinsic addresses src[0], a constant the front end wrote from the binding
// (air_intrinsics.c:2306-2347), through IBO slot numSsbos + index (ir3_image.c:50-52). The front end emits no deref,
// no handle and no texture_offset, so a non-constant index is refused by name rather than guessed at.
bool walkTextures(nir_shader* nir, Kernel& k, uint32_t* highestSampler, std::string* why, const air_shader_info* info = nullptr) {
    const std::string name = nir->info.name ? nir->info.name : "the kernel";
    *highestSampler = 0;
    bool anySampler = false;
    auto slot = [&](uint32_t index, const char* what, KernelTexture** out) -> bool {
        if (index >= kMaxTextureSlots) {
            return refuse(why, name + " addresses " + what + " " + std::to_string(index) + ": the tables hold " + std::to_string(kMaxTextureSlots) +
                                   " (0 to " + std::to_string(kMaxTextureSlots - 1) + ")");
        }
        *out = &k.textures[index];
        return true;
    };
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    nir_tex_instr* tex = nir_instr_as_tex(instr);
                    if (nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0 ||
                        nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle) >= 0 ||
                        nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0) {
                        return refuse(why, name + " samples a texture or sampler chosen at run time: only Metal's own [[texture(n)]] and [[sampler(m)]] indices are served");
                    }
                    KernelTexture* t = nullptr;
                    if (!slot(tex->texture_index, "texture", &t)) return false;
                    const char* dimName = nullptr;
                    uint8_t dim = 0;
                    if (!textureDim(tex->sampler_dim, &dim, &dimName)) {
                        return refuse(why, name + ": texture " + std::to_string(tex->texture_index) + " is " + dimName + ": not served yet");
                    }
                    if (t->kind == kTexImage) {
                        // the front end makes an index a TEXTURE or an IMAGE resource, never both (air_to_nir.c:2205-2223)
                        return refuse(why, name + " both samples and stores through texture " + std::to_string(tex->texture_index));
                    }
                    t->kind = kTexSampled;
                    t->dim = dim;
                    t->isArray = tex->is_array ? 1 : 0;
                    // a query's result is an integer whatever the texture holds (txs, query_levels...): the class comes
                    // from what reads its texels, as the fixture writer takes it
                    if (!nir_tex_instr_is_query(tex)) t->element = elementOf(tex->dest_type);
                    t->bits = 0;
                    t->read = 1;
                    if (nir_tex_instr_need_sampler(tex)) {
                        if (tex->sampler_index >= kMaxTextureSlots) {
                            return refuse(why, name + " addresses sampler " + std::to_string(tex->sampler_index) + ": the tables hold " +
                                                   std::to_string(kMaxTextureSlots) + " (0 to " + std::to_string(kMaxTextureSlots - 1) + ")");
                        }
                        k.samplerMask |= 1u << tex->sampler_index;
                        if (!anySampler || tex->sampler_index > *highestSampler) *highestSampler = tex->sampler_index;
                        anySampler = true;
                    }
                } else if (instr->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                    bool load = in->intrinsic == nir_intrinsic_image_load, store = in->intrinsic == nir_intrinsic_image_store;
                    bool size = in->intrinsic == nir_intrinsic_image_size || in->intrinsic == nir_intrinsic_image_levels || in->intrinsic == nir_intrinsic_image_samples;
                    if (in->intrinsic == nir_intrinsic_image_atomic || in->intrinsic == nir_intrinsic_image_atomic_swap) {
                        return refuse(why, name + " uses an image atomic: not served yet");
                    }
                    if (!load && !store && !size) continue;
                    if (!nir_src_is_const(in->src[0])) {
                        // an image at a mip level known only at run time (the front end's level slots): every slot of every
                        // such binding takes this access's shape, each naming its level of the binding (KernelTexture)
                        bool levels = false;
                        for (unsigned r = 0; info != nullptr && r < info->num_resources; r++) {
                            const air_resource& res = info->resources[r];
                            if (res.level_of_plus1 == 0) continue;
                            KernelTexture* t = nullptr;
                            if (!slot(res.index, "image", &t)) return false;
                            uint8_t dim = 0;
                            const char* dimName = nullptr;
                            if (!textureDim(nir_intrinsic_image_dim(in), &dim, &dimName)) {
                                return refuse(why, name + ": an image at a run-time level is " + dimName + ": not served yet");
                            }
                            t->kind = kTexImage;
                            t->dim = dim;
                            t->isArray = nir_intrinsic_image_array(in) ? 1 : 0;
                            t->levelOf = uint8_t(res.level_of_plus1);
                            t->level = res.level == ~0u ? 0xff : uint8_t(res.level);
                            if (store) {
                                t->element = elementOf(nir_intrinsic_src_type(in));
                                t->bits = uint8_t(nir_src_bit_size(in->src[3]));
                                t->write = 1;
                            } else if (load) {
                                t->element = elementOf(nir_intrinsic_dest_type(in));
                                t->bits = uint8_t(in->def.bit_size);
                                t->read = 1;
                            }
                            levels = true;
                        }
                        if (levels) continue;
                        return refuse(why, name + " stores or loads through an image chosen at run time: only Metal's own [[texture(n)]] indices are served");
                    }
                    uint32_t index = uint32_t(nir_src_as_uint(in->src[0]));
                    KernelTexture* t = nullptr;
                    if (!slot(index, "image", &t)) return false;
                    const char* dimName = nullptr;
                    uint8_t dim = 0;
                    if (!textureDim(nir_intrinsic_image_dim(in), &dim, &dimName)) {
                        return refuse(why, name + ": image " + std::to_string(index) + " is " + dimName + ": not served yet");
                    }
                    if (t->kind == kTexSampled) {
                        return refuse(why, name + " both samples and stores through texture " + std::to_string(index));
                    }
                    t->kind = kTexImage;
                    t->dim = dim;
                    t->isArray = nir_intrinsic_image_array(in) ? 1 : 0;
                    // the width is the value's own (the front end's src_type/dest_type carry the class without a size:
                    // "src_type=uint" in the listings); a half image stores a 16-bit value
                    if (store) {
                        t->element = elementOf(nir_intrinsic_src_type(in));
                        t->bits = uint8_t(nir_src_bit_size(in->src[3]));
                        t->write = 1;
                    } else if (load) {
                        t->element = elementOf(nir_intrinsic_dest_type(in));
                        t->bits = uint8_t(in->def.bit_size);
                        t->read = 1;
                    }
                }
            }
        }
    }
    k.numTextureSlots = 0;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) k.numTextureSlots = i + 1;
    }
    return true;
}

// --- the road from bitcode to an assembled variant, shared by compileAir and compileStage --------------------------------
// The front end's output and everything ir3 built on it, freed together when the compile is over (the Kernel and the
// Stage copy what they keep: the words, the immediates, the tables).
struct Translation {
    void* mem = nullptr;                  // ralloc context: the function constants, the NIR, the front end's info
    nir_shader* nir = nullptr;
    air_shader_info info{};
    ir3_shader* shader = nullptr;         // the hand-built shader; its variant hangs off it
    ir3_shader_variant* v = nullptr;
    uint32_t* bin = nullptr;              // the assembled binary (ralloc'd under the variant)
    uint8_t fbTargets[kMaxTextureSlots] = {};   // lowerFbRead's slots: n + 1 where colour attachment n is read
    uint32_t fbSamples = 1;               // the samples of the targets those slots read (compileStage's FB_SAMPLES)
    Translation() = default;
    Translation(const Translation&) = delete;
    Translation& operator=(const Translation&) = delete;
    ~Translation() {
        if (shader != nullptr) ralloc_free(shader);
        if (mem != nullptr) ralloc_free(mem);
    }
    const char* name() const { return nir != nullptr && nir->info.name ? nir->info.name : "the function"; }
};

// AIR to NIR: the front end, with the module's function constants as the pipeline supplied them (the rest not
// supplied: the front end tells the module so, and reads them as zero)
// a load of the known buffer at a constant offset inside its bytes: those bytes, as the load's components
bool foldKnownLoad(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    const KnownBuffer* known = static_cast<const KnownBuffer*>(data);
    if (intr->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1])) return false;
    if (nir_src_as_uint(intr->src[0]) != known->binding) return false;
    const unsigned bits = intr->def.bit_size, comps = intr->def.num_components;
    const uint64_t at = nir_src_as_uint(intr->src[1]);
    if (bits % 8 != 0 || at + uint64_t(comps) * (bits / 8) > known->bytes.size()) return false;
    if (!known->fold.empty()) {
        // (a read of bytes not all known stays a read: the draw's buffer has them)
        if (at + uint64_t(comps) * (bits / 8) > known->fold.size()) return false;
        for (uint64_t i = at; i < at + uint64_t(comps) * (bits / 8); i++) {
            if (known->fold[i] == 0) return false;
        }
    }
    nir_const_value values[NIR_MAX_VEC_COMPONENTS];
    for (unsigned c = 0; c < comps; c++) {
        uint64_t v = 0;
        memcpy(&v, known->bytes.data() + at + c * (bits / 8), bits / 8);   // (little-endian, as the GPU reads it)
        values[c] = nir_const_value_for_raw_uint(v, bits);
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_build_imm(b, comps, bits, values));
    return true;
}

// The front end's NIR of the modules specialised (translate with a known buffer), each translated once into a ralloc
// context of its own that is never freed: the front end's info points into it, and each specialisation gets a clone of
// the NIR with that info. Several threads specialise at once (each with its compiler): the list is under a lock, and a
// clone reads a kept NIR, which nothing writes once kept. Never more than kKeptTranslations and none given up (an info
// handed out must stay good): CoreAnimation's iOS 27 has two uber shaders.
struct KeptTranslation {
    uint64_t key;
    nir_shader* nir;
    air_shader_info info;
};
// (never destroyed, as the contexts are not: the list is what holds them, and destroyed at exit it left them reachable
// from nothing -- LeakSanitizer's 448 KB "leaked" in 168 blocks -- while a queue's thread still compiling as the process
// ends would have taken a destroyed lock)
std::mutex& gKeptLock = *new std::mutex;
std::condition_variable& gKeptChanged = *new std::condition_variable;
std::vector<KeptTranslation>& gKept = *new std::vector<KeptTranslation>;
std::vector<uint64_t>& gTranslating = *new std::vector<uint64_t>;   // (under gKeptLock) the keys a thread is translating now: the others wait for it
constexpr size_t kKeptTranslations = 6;

// T a clone of KEY's kept NIR, true; or false, and KEY marked as this thread's to translate (doneTranslating after).
// A thread that asks while another translates KEY waits for that one: the first specialisations of a module came three
// at a time, one to each queue of the plug-in, and each translated the whole uber shader (3.6 to 9.6 s on the phone)
bool translatedAgain(uint64_t key, Translation& t) {
    std::unique_lock<std::mutex> g(gKeptLock);
    for (;;) {
        for (const KeptTranslation& k : gKept) {
            if (k.key != key) continue;
            t.nir = nir_shader_clone(t.mem, k.nir);
            t.nir->options = ir3_get_compiler_options(theCompiler());   // (this thread's compiler's: the kept one's may be gone)
            t.info = k.info;
            return true;
        }
        if (std::find(gTranslating.begin(), gTranslating.end(), key) == gTranslating.end()) break;
        gKeptChanged.wait(g);
    }
    gTranslating.push_back(key);
    return false;
}

// KEY's translation by this thread over: T's NIR (made under its own context, with its info) kept, and T given a
// clone, when there is room (false otherwise: the context is then T's to free); the threads waiting for it woken
bool doneTranslating(uint64_t key, Translation* t) {
    std::lock_guard<std::mutex> g(gKeptLock);
    gTranslating.erase(std::remove(gTranslating.begin(), gTranslating.end(), key), gTranslating.end());
    gKeptChanged.notify_all();
    if (t == nullptr || gKept.size() >= kKeptTranslations) return false;
    gKept.push_back(KeptTranslation{key, t->nir, t->info});
    t->nir = nir_shader_clone(t->mem, gKept.back().nir);
    return true;
}

// store_scratch with no load_scratch anywhere: written and never read, taken away with the scratch size
bool dropUnreadScratch(nir_shader* nir) {
    bool reads = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch) reads = true;
            }
        }
    }
    if (reads || nir->scratch_size == 0) return false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_scratch) {
                    nir_instr_remove(instr);
                }
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    nir->scratch_size = 0;
    nir_opt_dce(nir);
    return true;
}

// A small scratch (the front end's allocas: load_scratch and store_scratch at offsets it computed, the whole shader's
// SCRATCH_SIZE) as a local array of dwords instead, which ir3 keeps in registers up to 256 bytes (ir3_nir.c's
// nir_lower_vars_to_scratch threshold, 16 * 16) and reads at an index computed at run time by relative addressing --
// where scratch is private memory, a round trip to RAM each read. RenderBox's filter_blur_fragment copies its kernel's
// offsets and weights into scratch and reads three of them back each turn of its loop, the texture coordinates waiting
// on them: 3.1-5.3 ms for 77x184 to 184x125 pixels on the phone, iconservicesagent's icons blocking the window server's
// frames behind them on the GPU. Every access must be one dwords can serve: 32-bit components at a 4-byte alignment,
// 64-bit ones as two dwords, an 8- or 16-bit scalar inside one dword (a store read, merged and written back); else the
// scratch is left as it is. ARCTURUS_ENGINE_KEEP_SCRATCH=1: never (a bisect).
bool scratchToLocal(nir_shader* nir) {
    if (nir->scratch_size == 0 || nir->scratch_size > 256 || getenv("ARCTURUS_ENGINE_KEEP_SCRATCH") != nullptr) return false;
    nir_function_impl* entry = nir_shader_get_entrypoint(nir);
    if (entry == nullptr) return false;
    std::vector<nir_intrinsic_instr*> uses;
    bool ok = true;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                const bool load = in->intrinsic == nir_intrinsic_load_scratch, store = in->intrinsic == nir_intrinsic_store_scratch;
                if (!load && !store) continue;
                if (impl != entry) ok = false;
                const unsigned bits = load ? in->def.bit_size : in->src[0].ssa->bit_size;
                const unsigned comps = load ? in->def.num_components : in->src[0].ssa->num_components;
                const unsigned align = nir_intrinsic_align(in);
                if (bits == 32 || bits == 64) ok = ok && align >= 4;
                else if (bits == 16) ok = ok && comps == 1 && align >= 2;
                else if (bits == 8) ok = ok && comps == 1;
                else ok = false;
                uses.push_back(in);
            }
        }
    }
    if (!ok || uses.empty()) return false;
    const unsigned words = (nir->scratch_size + 3) / 4;
    nir_variable* var = nir_local_variable_create(entry, glsl_array_type(glsl_uint_type(), words, 0), "hakios_scratch");
    nir_builder b = nir_builder_create(entry);
    for (nir_intrinsic_instr* in : uses) {
        b.cursor = nir_before_instr(&in->instr);
        const bool load = in->intrinsic == nir_intrinsic_load_scratch;
        nir_def* off = in->src[load ? 0 : 1].ssa;
        if (off->bit_size != 32) off = nir_u2u32(&b, off);
        nir_def* word = nir_ushr_imm(&b, off, 2);
        auto at = [&](nir_def* index) { return nir_build_deref_array(&b, nir_build_deref_var(&b, var), index); };
        const unsigned bits = load ? in->def.bit_size : in->src[0].ssa->bit_size;
        const unsigned comps = load ? in->def.num_components : in->src[0].ssa->num_components;
        if (load) {
            nir_def* got[NIR_MAX_VEC_COMPONENTS];
            for (unsigned c = 0; c < comps; c++) {
                if (bits == 32) {
                    got[c] = nir_load_deref(&b, at(nir_iadd_imm(&b, word, c)));
                } else if (bits == 64) {
                    nir_def* lo = nir_load_deref(&b, at(nir_iadd_imm(&b, word, 2 * c)));
                    nir_def* hi = nir_load_deref(&b, at(nir_iadd_imm(&b, word, 2 * c + 1)));
                    got[c] = nir_pack_64_2x32_split(&b, lo, hi);
                } else {
                    nir_def* w = nir_load_deref(&b, at(word));
                    nir_def* shift = nir_imul_imm(&b, nir_iand_imm(&b, off, 3), 8);
                    got[c] = nir_u2uN(&b, nir_ushr(&b, w, shift), bits);
                }
            }
            nir_def_rewrite_uses(&in->def, nir_vec(&b, got, comps));
        } else {
            nir_def* value = in->src[0].ssa;
            const unsigned mask = nir_intrinsic_write_mask(in);
            for (unsigned c = 0; c < comps; c++) {
                if (!((mask >> c) & 1)) continue;
                nir_def* v = nir_channel(&b, value, c);
                if (bits == 32) {
                    nir_store_deref(&b, at(nir_iadd_imm(&b, word, c)), v, 1);
                } else if (bits == 64) {
                    nir_store_deref(&b, at(nir_iadd_imm(&b, word, 2 * c)), nir_unpack_64_2x32_split_x(&b, v), 1);
                    nir_store_deref(&b, at(nir_iadd_imm(&b, word, 2 * c + 1)), nir_unpack_64_2x32_split_y(&b, v), 1);
                } else {
                    nir_deref_instr* d = at(word);
                    nir_def* shift = nir_imul_imm(&b, nir_iand_imm(&b, off, 3), 8);
                    nir_def* keep = nir_inot(&b, nir_ishl(&b, nir_imm_int(&b, int((1u << bits) - 1)), shift));
                    nir_def* w = nir_iand(&b, nir_load_deref(&b, d), keep);
                    nir_store_deref(&b, d, nir_ior(&b, w, nir_ishl(&b, nir_u2u32(&b, v), shift)), 1);
                }
            }
        }
        nir_instr_remove(&in->instr);
    }
    nir_metadata_preserve(entry, nir_metadata_control_flow);
    nir->scratch_size = 0;
    return true;
}

// ARCTURUS_ENGINE_PHASES=1: each phase of a stage's compile timed, on standard error (where a specialisation's time goes)
void phase(const char* what) {
    static const bool on = getenv("ARCTURUS_ENGINE_PHASES") != nullptr;
    if (!on) return;
    static thread_local std::chrono::steady_clock::time_point last;
    const auto now = std::chrono::steady_clock::now();
    if (what != nullptr) std::fprintf(stderr, "phase: %-28s %8.1f ms\n", what, std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
}

bool translate(const void* bitcode, size_t size, Translation& t, std::string* why, const FunctionConstants& supplied, const KnownBuffer* known = nullptr) {
    phase(nullptr);
    t.mem = ralloc_context(nullptr);
    // A specialisation (KNOWN given) of a module and constants translated before starts from a copy of that NIR: an
    // uber shader's specialisations differ in the buffer alone, and the front end's 190 ms (this machine) of each was
    // the same work again
    uint64_t key = 0;
    if (known != nullptr) {
        key = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < size; i++) key = (key ^ static_cast<const uint8_t*>(bitcode)[i]) * 0x100000001b3ull;
        for (const FunctionConstant& f : supplied) {
            key = (key ^ (uint64_t(f.index) * 0x9e3779b97f4a7c15ull ^ f.bits)) * 0x100000001b3ull;
            for (uint64_t m : f.more) key = (key ^ m) * 0x100000001b3ull;
        }
        for (const LinkedFunction& l : tLinked) {
            for (uint8_t b : l.bitcode) key = (key ^ b) * 0x100000001b3ull;
            for (char ch : l.name) key = (key ^ uint8_t(ch)) * 0x100000001b3ull;
        }
        key ^= size;
        if (translatedAgain(key, t)) {
            phase("air_to_nir (a copy)");
        }
    }
    if (t.nir == nullptr) {
        // (a first specialisation of its module translates into a context of its own, to be kept: keepTranslation)
        void* mem = known != nullptr ? ralloc_context(nullptr) : t.mem;
        air_constant_value* constants = nullptr;
        unsigned numConstants = air_module_function_constants(mem, bitcode, size, &constants);
        // and the constants the linked functions' modules declare that this one does not: a pipeline's constants are
        // its functions' (VFX's vfx::curves::spline::filled_* read kCurveFunctionConstantSpline_FillRule, which the
        // fragment function that links them never declares)
        for (const LinkedFunction& l : tLinked) {
            air_constant_value* more = nullptr;
            const unsigned numMore = air_module_function_constants(mem, l.bitcode.data(), l.bitcode.size(), &more);
            for (unsigned j = 0; j < numMore; j++) {
                bool have = false;
                for (unsigned i = 0; i < numConstants && !have; i++) have = constants[i].index == more[j].index;
                if (have) continue;
                constants = reralloc(mem, constants, air_constant_value, numConstants + 1);
                constants[numConstants++] = more[j];
            }
        }
        for (const FunctionConstant& f : supplied) {
            for (unsigned i = 0; i < numConstants; i++) {
                if (constants[i].index == f.index) {
                    constants[i].bits = f.bits;
                    for (unsigned m = 0; m < 3; m++) constants[i].more[m] = f.more[m];
                    constants[i].supplied = true;
                }
            }
        }
        air_to_nir_options options{};
        options.constants = constants;
        options.num_constants = numConstants;
        air_stage_in stageIn{};
        if (tStageIn != nullptr) {
            for (const KernelStageInput::Attribute& a : tStageIn->attributes) {
                if (stageIn.num_attributes == 31) break;
                stageIn.attributes[stageIn.num_attributes++] = air_stage_in_attribute{a.location, a.format, a.offset, a.bufferIndex};
            }
            for (const KernelStageInput::Layout& l : tStageIn->layouts) {
                if (stageIn.num_layouts == 31) break;
                stageIn.layouts[stageIn.num_layouts++] = air_stage_in_layout{l.bufferIndex, l.stride, l.stepFunction, l.stepRate};
            }
            stageIn.index_type = tStageIn->indexType;
            stageIn.index_buffer_index = tStageIn->indexBufferIndex;
            options.stage_in = &stageIn;
        }
        std::vector<air_stitch_function> linked;
        for (const LinkedFunction& l : tLinked) linked.push_back(air_stitch_function{l.name.c_str(), l.bitcode.data(), l.bitcode.size()});
        options.linked = linked.empty() ? nullptr : linked.data();
        options.num_linked = unsigned(linked.size());
        const char* error = nullptr;
        t.nir = air_to_nir(mem, bitcode, size, nullptr, &options, ir3_get_compiler_options(theCompiler()), &t.info, &error);
        if (t.nir == nullptr) {
            if (mem != t.mem) {
                doneTranslating(key, nullptr);
                ralloc_free(mem);
            }
            return refuse(why, std::string("the front end refused it: ") + (error ? error : "no reason given"));
        }
        phase("air_to_nir");
        if (mem != t.mem && !doneTranslating(key, &t)) {
            // (not kept: T takes the context over, freed with it)
            ralloc_steal(t.mem, mem);
        }
    }
    // the known buffer's reads folded, its offsets folded first (a field's offset is the front end's arithmetic on the
    // pointer), until nothing more folds: a value read may decide the offset of another read
    // (called directly, not under NIR_PASS: a debug build validates the whole shader after each, and an uber shader
    // takes rounds of this. nir_copy_prop's own answer does not count: on CoreAnimation's uber shader it says it made
    // progress every time, 21 000 rounds and on)
    for (bool progress = known != nullptr; progress;) {
        nir_copy_prop(t.nir);
        progress = nir_opt_constant_folding(t.nir);
        progress = nir_shader_intrinsics_pass(t.nir, foldKnownLoad, nir_metadata_control_flow, const_cast<KnownBuffer*>(known)) || progress;
    }
    // ...and the branches the folded values decide taken away at once, with what only they used: ir3's own passes
    // would do the same, but only after running over the whole uber shader first (ir3_finalize_nir, 494 of a
    // specialisation's 700 ms on this machine)
    if (known != nullptr && getenv("ARCTURUS_ENGINE_NO_EARLY_DCE") == nullptr) {
        for (bool progress = true; progress;) {
            progress = nir_opt_dead_cf(t.nir);
            progress = nir_opt_dce(t.nir) || progress;
            progress = nir_copy_prop(t.nir) || progress;
            progress = nir_opt_constant_folding(t.nir) || progress;
        }
        // (the local arrays of the branches gone: the front end makes an alloca load_scratch and store_scratch, and a
        // store has an effect DCE keeps. With no load left the stores are dead, and so is the private memory the
        // module asked for -- left, ir3 gave a stage of 64 words 512 bytes a fiber, and compileStage compiled it a
        // second time without its preamble for that)
        dropUnreadScratch(t.nir);
    }
    phase("the known buffer folded");
    return true;
}

// IEEE half bits to float, for the lod clamps air_sampler_state keeps as halves
float floatOfHalf(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16, exp = (h >> 10) & 0x1f, mant = h & 0x3ffu;
    uint32_t bits;
    if (exp == 0) {
        float v = float(mant) / 16777216.0f;   // subnormal: mant * 2^-24
        return (h & 0x8000u) ? -v : v;
    }
    bits = exp == 31 ? sign | 0x7f800000u | (mant << 13) : sign | ((exp + 112) << 23) | (mant << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// Each constexpr sampler the function declares, as Metal's descriptor (air_sampler_state's fields onto MTLSampler.h's
// numbering: AIR's clamp_to_zero 0 / clamp_to_edge 1 / repeat 2 / mirrored_repeat 3 / clamp_to_border 4 are Metal's
// 4 / 0 / 2 / 3 / 5; the filters, the mip filter and the border colour share Metal's numbers; coord::pixel is the
// descriptor's normalizedCoordinates false) and made into its TEX_SAMP words as the API's samplers are (makeSampler).
// Refused by name: what makeSampler does not serve.
bool inlineSamplersOf(const Translation& t, std::vector<std::pair<uint32_t, Sampler>>* out, std::string* why) {
    static const uint32_t kAddress[5] = {4, 0, 2, 3, 5};
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.kind != AIR_RESOURCE_SAMPLER || !r.inline_sampler) continue;
        const air_sampler_state& st = r.sampler;
        const std::string what = std::string(t.name()) + "'s constexpr sampler at index " + std::to_string(r.index);
        SamplerDesc d;
        for (int a = 0; a < 3; a++) {
            if (unsigned(st.address[a]) > 4) return refuse(why, what + " has address mode " + std::to_string(unsigned(st.address[a])) + ", which AIR does not have");
        }
        d.sAddress = kAddress[st.address[0]];
        d.tAddress = kAddress[st.address[1]];
        d.rAddress = kAddress[st.address[2]];
        // (bicubic: the TP's cubic filter, makeSampler's 2)
        d.minFilter = st.min_filter == AIR_SAMPLER_BICUBIC ? 2 : st.min_filter == AIR_SAMPLER_LINEAR ? 1 : 0;
        d.magFilter = st.mag_filter == AIR_SAMPLER_BICUBIC ? 2 : st.mag_filter == AIR_SAMPLER_LINEAR ? 1 : 0;
        d.mipFilter = unsigned(st.mip_filter);
        d.normalizedCoordinates = !st.pixel_coord;
        // AIR keeps MSL's compare_func numbering (none 0, less 1, less_equal 2, greater 3, greater_equal 4, equal 5,
        // not_equal 6, always 7, never 8 -- CoreAnimation's constexpr samplers all carry 8): none and never are a sampler
        // that does not compare, which is what an ordinary sample() reads it as; the rest are MTLCompareFunction's (Less 1,
        // Equal 2, LessEqual 3, Greater 4, NotEqual 5, GreaterEqual 6, Always 7), which makeSampler serves for the API's
        // samplers -- VFX's particle_quad_vert samples its shadow map through one
        static const uint32_t kCompare[9] = {0, 1, 3, 4, 6, 2, 5, 7, 0};
        if (unsigned(st.compare_func) > 8) {
            return refuse(why, what + " compares with compare_func " + std::to_string(st.compare_func) + ", which MSL does not have");
        }
        d.compareFunction = kCompare[st.compare_func];
        d.maxAnisotropy = st.max_anisotropy == 0 ? 1 : st.max_anisotropy;
        d.lodMinClamp = floatOfHalf(st.lod_min);
        d.lodMaxClamp = floatOfHalf(st.lod_max);
        d.borderColor = st.border_color;
        Sampler s;
        std::string swhy;
        if (!makeSampler(d, &s, &swhy)) {
            return refuse(why, what + ": " + swhy);
        }
        out->push_back({r.index, s});
    }
    return true;
}

// The slot the front end reserves for air.get_null_texture_*, which the runtime owes a 1x1 texture of its own
// (nir_air.h). A draw binds one (CommandQueue::nullTexture); a dispatch does not yet, so a kernel asking for it is
// refused here rather than at every dispatch. A stage's slot is marked in the kernel's table for the draw to find.
bool nullTextures(const Translation& t, Kernel& k, bool served, std::string* why) {
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.kind != AIR_RESOURCE_TEXTURE || !r.null_texture) continue;
        if (!served) {
            return refuse(why, std::string(t.name()) + " asks for Metal's null texture at index " + std::to_string(r.index) + ": not served in a dispatch yet");
        }
        // (a slot no instruction samples stays kTexNone: nothing is bound there, as for any declared and unread texture)
        if (r.index < kMaxTextureSlots && k.textures[r.index].kind == kTexSampled) k.textures[r.index].isNull = 1;
    }
    return true;
}

// Which order the lowering runs in, because the two consumers Mesa has for this NIR disagree and the fixtures follow
// one each (tools/mesa/ir3-dump.patch runs the same two orders, so a fixture and an in-process compile agree):
//   kCompute   what ir3_cmdline.c's AIR path does and this file always did for a kernel: nir_lower_io BEFORE
//              ir3_nir_lower_io_to_temporaries. A kernel has no IO variables, so the order is moot for it, and the
//              fill_id/tex_* fixtures were written by it; it stays so that they do not move.
//   kGraphics  turnip's (tu_shader.cc:2527, then ir3_nir_post_finalize's nir_lower_io, ir3_nir.c:755-757):
//              ir3_nir_lower_io_to_temporaries on the IO VARIABLES, nir_lower_io inside ir3_nir_post_finalize with
//              nir_lower_io_lower_64bit_to_32 added. Run the other way round, io_to_temporaries finds no variables to
//              copy and leaves orphan `out@position-temp` temporaries whose undef stores only nir_opt_undef removes
//              later (air-vs-fs.md, the logged tri_vary_vs NIR) -- the right output by luck, and a second store_output
//              to one slot would win in ir3's setup_output (ir3_compiler_nir.c:5239-5242).
enum class PassOrder { kCompute, kGraphics };

// NIR to an assembled ir3 variant: the lowering the consumer owes, the hand-built shader and variant as Mesa's own
// command-line compiler builds them (ir3_cmdline.c:491-507) with what alloc_variant would have set (ir3_shader.c:
// 279-355), ir3_compile_shader_nir, one ir3_shader_assemble (it frees the constant data it appends to the binary, so
// there is no second call)
// A framebuffer fetch lowered here, before ir3_nir_post_finalize would do it, so that the layer it reads can be what it
// always is on this road: 0. nir_lower_fb_read builds txf_ms_fb's coordinate from load_layer_id (which ir3 then makes a
// flat varying of VARYING_SLOT_LAYER, which no vertex stage here writes: layered targets are refused) and its sample
// from load_sample_id. A single-sample target's one sample is 0 too; a multisample target's is the sample the stage runs
// for (lowerFbRead). Only reads the lowering itself added are zeroed: one the shader made of its own is left for the
// draw to refuse by name.
// tools/mesa/ir3-dump.patch runs the same, so that a fixture and a compile here agree.
namespace {
struct FbReadCounts {
    unsigned layer = 0, sample = 0;
    bool keepSample = false;   // a multisample target's fetch: the sample id the lowering added is the stage's own
};
bool countLayerSample(nir_builder*, nir_intrinsic_instr* in, void* data) {
    auto* c = static_cast<FbReadCounts*>(data);
    c->layer += in->intrinsic == nir_intrinsic_load_layer_id;
    c->sample += in->intrinsic == nir_intrinsic_load_sample_id;
    return false;
}
bool zeroLayerSample(nir_builder* b, nir_intrinsic_instr* in, void* data) {
    const auto* own = static_cast<const FbReadCounts*>(data);
    if (!((in->intrinsic == nir_intrinsic_load_layer_id && own->layer == 0) ||
          (in->intrinsic == nir_intrinsic_load_sample_id && own->sample == 0 && !own->keepSample))) {
        return false;
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def_rewrite_uses(&in->def, nir_imm_intN_t(b, 0, in->def.bit_size));
    nir_instr_remove(&in->instr);
    return true;
}
}  // namespace

// Varyings cross the VPC at 32 bits. ir3 keeps a 16-bit vertex output in a half register, and SP_VS_OUT_REG's 8-bit
// regid has no room for ir3's HALF_REG_ID, so the VPC read the full register of that number -- another register in the
// merged file: probe 9d2's half4 colour came out 255 0 0 where tri_color's was due. turnip never meets this (its vertex
// outputs are 32-bit); CoreAnimation's fixed_vert writes its colour and texcoords as half. So after nir_lower_io a
// 16-bit store_output is widened, and a fragment stage's 16-bit input is read at 32 bits and narrowed, the VPC holding
// 32 bits on both sides. The fixture writer (tools/mesa/ir3-dump.patch: widen_half_varyings) runs the same pass.
bool widenHalfVarying(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    const bool store = intr->intrinsic == nir_intrinsic_store_output && b->shader->info.stage == MESA_SHADER_VERTEX;
    const bool load = (intr->intrinsic == nir_intrinsic_load_interpolated_input || intr->intrinsic == nir_intrinsic_load_input) &&
                      b->shader->info.stage == MESA_SHADER_FRAGMENT;
    if (store) {
        if (nir_src_bit_size(intr->src[0]) != 16) return false;
        const nir_alu_type t = nir_intrinsic_src_type(intr);
        const nir_alu_type base = nir_alu_type_get_base_type(t);
        b->cursor = nir_before_instr(&intr->instr);
        nir_def* w = base == nir_type_float ? nir_f2f32(b, intr->src[0].ssa) : base == nir_type_int ? nir_i2i32(b, intr->src[0].ssa) : nir_u2u32(b, intr->src[0].ssa);
        nir_src_rewrite(&intr->src[0], w);
        nir_intrinsic_set_src_type(intr, nir_alu_type(base | 32));
        return true;
    }
    if (load) {
        if (intr->def.bit_size != 16) return false;
        const nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
        nir_intrinsic_instr* wide = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
        wide->def.bit_size = 32;
        nir_intrinsic_set_dest_type(wide, nir_alu_type(base | 32));
        b->cursor = nir_before_instr(&intr->instr);
        nir_builder_instr_insert(b, &wide->instr);
        nir_def* n = base == nir_type_float ? nir_f2f16(b, &wide->def) : nir_u2u16(b, &wide->def);
        nir_def_rewrite_uses(&intr->def, n);
        nir_instr_remove(&intr->instr);
        return true;
    }
    return false;
}

// A sampler prefetch's sampler is the one the function samples its texture with. ir3 writes the texture's index there
// instead (get_tex_samp_tex_src, non-bindless: info.samp_idx = tex->texture_index), which in GL, where the two are
// always one index, is the same number; Metal binds textures and samplers apart, and QuartzCore's home_affordance_base
// samples [[texture(3)]] through the constexpr sampler at 0 -- its prefetch named sampler 3, which nothing was bound
// at. The pairs are read off the NIR before ir3's variant lowering (it works on a clone); a texture sampled through two
// different samplers cannot be told apart here and is refused. The fixture writer runs the same correction.
bool fixPrefetchSamplers(nir_shader* nir, ir3_shader_variant* v, std::string* name, std::string* why) {
    uint8_t samplerOf[32];
    memset(samplerOf, 0xfe, sizeof samplerOf);   // 0xfe: not sampled; 0xff: through more than one sampler
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* tex = nir_instr_as_tex(instr);
                if (!nir_tex_instr_need_sampler(tex) || tex->texture_index >= 32) continue;
                uint8_t& s = samplerOf[tex->texture_index];
                s = s == 0xfe ? uint8_t(tex->sampler_index) : s == tex->sampler_index ? s : 0xff;
            }
        }
    }
    for (unsigned i = 0; i < v->num_sampler_prefetch; i++) {
        ir3_sampler_prefetch& p = v->sampler_prefetch[i];
        if (p.bindless || p.tex_id >= 32 || samplerOf[p.tex_id] == 0xfe) continue;
        if (samplerOf[p.tex_id] == 0xff) {
            return refuse(why, *name + " prefetches texture " + std::to_string(p.tex_id) + ", which it samples through more than one sampler");
        }
        p.samp_id = samplerOf[p.tex_id];
    }
    return true;
}

// A 16-bit screen-space derivative is taken at 32 bits. ir3 emits dsx and dsy at the source's own size, and on the
// phone dsx.f16 returned the y derivative: probe 9u2's fwidth of y / 64, whose x derivative is 0, came out 1/32 in half
// and 1/64 in float. CoreAnimation's rounded-rect coverage is fwidth of a half texcoord, and with the wrong one its
// edges were noise. The value is widened, its derivative taken, and narrowed again; the same pass is in the fixture
// writer (tools/mesa/ir3-dump.patch: lower_half_derivatives), so the fixtures are what compileStage makes.
// an SSBO access's buffer index plus *DATA (compileStage's iboBase): the index source of load_ssbo, store_ssbo and the
// two atomics, the forms the AIR front end emits (air_to_nir.c)
bool shiftSsbo(nir_builder* b, nir_intrinsic_instr* intr, void* data) {
    int src;
    switch (intr->intrinsic) {
    case nir_intrinsic_load_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap:
    case nir_intrinsic_get_ssbo_size: src = 0; break;
    case nir_intrinsic_store_ssbo: src = 1; break;
    default: return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_src_rewrite(&intr->src[src], nir_iadd_imm(b, intr->src[src].ssa, *static_cast<const uint32_t*>(data)));
    return true;
}

// load_point_coord as a load of a vec2 shader input at VARYING_SLOT_PNTC, one variable for every read of it
bool lowerPointCoord(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    if (intr->intrinsic != nir_intrinsic_load_point_coord) return false;
    nir_variable* pc = nir_find_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_PNTC);
    if (pc == nullptr) {
        pc = nir_create_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_PNTC, glsl_vec_type(2));
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, nir_load_var(b, pc));
    nir_instr_remove(&intr->instr);
    return true;
}

// uclz (count leading zeros) has no ir3 translation: ir3 reports "Unhandled ALU op: uclz" and ends the process --
// Resident Evil 4's CubemapFilterCS, from AIR's air.clz. As 31 - ufind_msb(x), which ir3 has: ufind_msb of 0 is -1, so
// zero gives 32 with no select. A narrower operand is counted in 32 bits and the difference taken off; a 64-bit one
// is its high half's count, or 32 and the low half's when the high half is 0.
bool lowerUclz(nir_builder* b, nir_instr* instr, void*) {
    if (instr->type != nir_instr_type_alu) return false;
    nir_alu_instr* alu = nir_instr_as_alu(instr);
    if (alu->op != nir_op_uclz) return false;
    b->cursor = nir_before_instr(instr);
    nir_def* x = nir_ssa_for_alu_src(b, alu, 0);
    auto clz32 = [&](nir_def* v) { return nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, v)); };
    nir_def* r;
    if (x->bit_size == 64) {
        nir_def* hi = nir_unpack_64_2x32_split_y(b, x);
        nir_def* lo = nir_unpack_64_2x32_split_x(b, x);
        r = nir_bcsel(b, nir_ieq_imm(b, hi, 0), nir_iadd_imm(b, clz32(lo), 32), clz32(hi));
    } else if (x->bit_size < 32) {
        r = nir_iadd_imm(b, clz32(nir_u2u32(b, x)), -int64_t(32 - x->bit_size));
    } else {
        r = clz32(x);
    }
    nir_def_replace(&alu->def, r);
    return true;
}

bool lowerHalfDerivative(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    switch (intr->intrinsic) {
    case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse:
        break;
    default:
        return false;
    }
    if (intr->def.bit_size != 16) return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def* wide = nir_f2f32(b, intr->src[0].ssa);
    nir_intrinsic_instr* d = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
    d->num_components = intr->num_components;
    d->src[0] = nir_src_for_ssa(wide);
    nir_def_init(&d->instr, &d->def, intr->num_components, 32);
    nir_builder_instr_insert(b, &d->instr);
    nir_def_rewrite_uses(&intr->def, nir_f2f16(b, &d->def));
    nir_instr_remove(&intr->instr);
    return true;
}

// Each fetch then becomes an ordinary texel fetch (txf, lod 0) of a texture slot of its target's own: the lowest slot
// the function does not sample, taken in the order the targets are first read. (Not one past the highest sampled slot:
// the front end's null texture sits high in the table, and CoreAnimation's fixed_frag_lph_cpf, which samples it and
// reads its target, would then need a 17th.) ir3's own non-bindless fetch gives every fetch
// INSTRUCTION a slot of its own (num_samp, then num_samp++), so two reads of one target took two slots and a read of
// [[color(1)]] could not be told from one of [[color(0)]]; here two reads of a target share a slot and each target has
// one, which the draw fills with that attachment's view (KernelTexture::fbTarget). FB_TARGETS: n + 1 at each such slot.
// SAMPLES above 1: the targets are multisample (the pipeline's rasterSampleCount), each pixel's samples side by side in
// their tiles, which a 2D texel fetch at the pixel does not address -- it read another place of the picture, and Maps'
// roads, shores and hillshade, which blend with what is under them by fetching it, came out in blocks of the wrong
// colour. There the fetch is txf_ms (isamm) of the stage's own sample from the target as the 2D multisample texture it
// is, and the stage runs once a sample (uses_sample_shading: ir3's per_samp, the draw's PER_SAMP_MODE), as Metal runs
// a fragment function that reads a multisample colour attachment and as turnip runs one that reads a multisample input
// attachment. False with *WHY when the slots would run past the table.
bool lowerFbRead(nir_shader* nir, uint8_t fbTargets[kMaxTextureSlots], uint32_t samples, std::string* why) {
    if (nir->info.stage != MESA_SHADER_FRAGMENT || !nir->info.fs.uses_fbfetch_output) return true;
    const bool multisample = samples > 1;
    FbReadCounts own;
    nir_shader_intrinsics_pass(nir, countLayerSample, nir_metadata_all, &own);
    own.keepSample = multisample;
    nir_lower_fb_read(nir);
    nir_shader_intrinsics_pass(nir, zeroLayerSample, nir_metadata_control_flow, &own);
    int slotOf[kMaxTextureSlots];   // a target's slot, -1 before its first read
    for (int& x : slotOf) x = -1;
    unsigned nextFree = 0;
    bool ok = true;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* fb = nir_instr_as_tex(instr);
                if (fb->op != nir_texop_txf_ms_fb) continue;
                const int h = nir_tex_instr_src_index(fb, nir_tex_src_texture_handle), c = nir_tex_instr_src_index(fb, nir_tex_src_coord);
                const unsigned target = h >= 0 && nir_src_is_const(fb->src[h].src) ? unsigned(nir_src_as_uint(fb->src[h].src)) : 0;
                if (target >= kMaxTextureSlots || c < 0) {
                    ok = false;
                    continue;
                }
                if (slotOf[target] < 0) {
                    while (nextFree < kMaxTextureSlots && BITSET_TEST(nir->info.textures_used, nextFree)) nextFree++;
                    if (nextFree >= kMaxTextureSlots) {
                        ok = false;
                        continue;
                    }
                    slotOf[target] = int(nextFree++);
                }
                const unsigned slot = unsigned(slotOf[target]);
                const int ms = nir_tex_instr_src_index(fb, nir_tex_src_ms_index);
                if (multisample && ms < 0) {
                    ok = false;
                    continue;
                }
                b.cursor = nir_before_instr(instr);
                nir_def* coord = fb->src[c].src.ssa;
                nir_tex_instr* tx = nir_tex_instr_create(nir, 2);
                tx->op = multisample ? nir_texop_txf_ms : nir_texop_txf;
                tx->sampler_dim = multisample ? GLSL_SAMPLER_DIM_MS : GLSL_SAMPLER_DIM_2D;
                tx->coord_components = 2;
                tx->dest_type = nir_type_float32;
                tx->texture_index = slot;
                tx->sampler_index = 0;
                tx->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, coord, 2));
                tx->src[1] = multisample ? nir_tex_src_for_ssa(nir_tex_src_ms_index, fb->src[ms].src.ssa)
                                         : nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
                nir_def_init(&tx->instr, &tx->def, 4, 32);
                nir_builder_instr_insert(&b, &tx->instr);
                nir_def_rewrite_uses(&fb->def, &tx->def);
                nir_instr_remove(instr);
                BITSET_SET(nir->info.textures_used, slot);
                fbTargets[slot] = uint8_t(target + 1);
            }
        }
        nir_metadata_preserve(impl, nir_metadata_control_flow);
    }
    if (!ok) {
        return refuse(why, std::string(nir->info.name ? nir->info.name : "the function") +
                               " reads its render targets through slots past the 16 the table holds, or with no sample to read");
    }
    // (once a sample: ir3 reads it as per_samp, which compileStage gives the draw as Stage::perSamp)
    if (multisample) nir->info.fs.uses_sample_shading = true;
    return true;
}

// Whether a fragment stage needs its 2x2 quads whole -- helper lanes for the pixels its primitive does not cover --
// as nir_shader_gather_info would say (gather_tex_info, gather_intrinsic_info): a sample with an implicit level, or a
// derivative. ir3 sets need_pixlod and need_full_quad from it (SP_FS_CTRL_REG0's PIXLODENABLE, LODPIXMASK); the AIR front
// end does not run gather_info, and without the flag a quad straddling two triangles of one mesh worked its level from
// lanes that were never shaded: sokol's mipmap sample drew a line of the smallest levels along every quad's diagonal,
// probe 9lod 128 pixels of levels 2 to 6 on its quad's diagonal where all are level 0.
bool needsQuadHelpers(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex && nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr))) return true;
                if (instr->type != nir_instr_type_intrinsic) continue;
                switch (nir_instr_as_intrinsic(instr)->intrinsic) {
                case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
                case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse:
                    return true;
                default:
                    break;
                }
            }
        }
    }
    return false;
}

// Whether a stage works across its subgroup (a SIMD-group to Metal): asks its size or its lane, or reads, votes, reduces
// or shuffles over it. Quad operations are not among them: a quad is four lanes at any wave size.
bool usesSubgroup(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const char* name = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
                if (strncmp(name, "quad_", 5) == 0) continue;
                for (const char* word : {"subgroup", "ballot", "vote", "shuffle", "reduce", "scan", "read_invocation", "read_first_invocation", "elect", "rotate"}) {
                    if (strstr(name, word) != nullptr) return true;
                }
            }
        }
    }
    return false;
}

bool compileVariant(Translation& t, PassOrder order, std::string* why) {
    ir3_compiler* compiler = theCompiler();
    nir_shader* nir = t.nir;
    // what the consumer owes before ir3: the front end emits NIR's own system values, as the SPIR-V one does
    nir_lower_system_values(nir);
    nir_lower_compute_system_values(nir, nullptr);   // a no-op outside compute, run for every stage as ir3_cmdline.c runs it
    // [[point_coord]] is a varying the hardware fills for a point sprite (VPC_VARYING_PS_REPL_MODE), not a system value
    // ir3 knows: left as load_point_coord, ir3 reports "Unhandled intrinsic" and then reaches unreachable(), which a
    // release build turns into a trap in the application -- backboardd, for CoreAnimation's fixed_frag_lph_cpf. turnip
    // has it as a VARYING_SLOT_PNTC input (nir_lower_sysvals_to_varyings, which takes the system-value variable; the
    // front end emits the intrinsic itself, hence lowerPointCoord); the link gives that input its replacement.
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_shader_intrinsics_pass(nir, lowerPointCoord, nir_metadata_control_flow, nullptr);
    }
    if (order == PassOrder::kCompute) {
        nir_lower_io(nir, nir_variable_mode(nir_var_shader_in | nir_var_shader_out), ir3_glsl_type_size,
                     nir_lower_io_use_interpolated_input_intrinsics);
    }
    ir3_shader_nir_options nirOptions{};
    nir_shader_intrinsics_pass(nir, lowerHalfDerivative, nir_metadata_control_flow, nullptr);
    nir_shader_instructions_pass(nir, lowerUclz, nir_metadata_control_flow, nullptr);
    ir3_nir_lower_io_to_temporaries(nir);
    scratchToLocal(nir);
    ir3_finalize_nir(compiler, &nirOptions, nir);
    phase("ir3_finalize_nir");
    if (!lowerFbRead(nir, t.fbTargets, t.fbSamples, why)) return false;

    t.shader = static_cast<ir3_shader*>(rzalloc_size(nullptr, sizeof(ir3_shader)));
    t.shader->compiler = compiler;
    t.shader->type = nir->info.stage;
    t.shader->nir = nir;
    ir3_nir_post_finalize(t.shader);
    phase("ir3_nir_post_finalize");
    // (and what the widening left -- f2f16 of an f2f32 -- folded as ir3's own passes leave nothing to fold: its variant
    // lowering asserts that the loop has no more to do)
    if (nir_shader_intrinsics_pass(nir, widenHalfVarying, nir_metadata_control_flow, nullptr)) {
        ir3_optimize_loop(compiler, &t.shader->options.nir_options, nir);
    }
    ir3_shader_variant* v = static_cast<ir3_shader_variant*>(rzalloc_size(t.shader, sizeof(ir3_shader_variant)));
    t.v = v;
    v->type = t.shader->type;   // the key stays zero: no ucp, msaa, sample shading or rasterflat (ir3_cmdline.c:336, 504)
    // ... but a post-tessellation stage's: the patch's kind, which ir3_nir_lower_tess_eval reads its inputs by
    if (v->type == MESA_SHADER_TESS_EVAL) {
        v->key.tessellation = nir->info.tess._primitive_mode == TESS_PRIMITIVE_QUADS ? IR3_TESS_QUADS : IR3_TESS_TRIANGLES;
    }
    v->compiler = compiler;
    v->const_state = static_cast<struct ir3_const_state*>(rzalloc_size(v, sizeof(struct ir3_const_state)));
    // the driver UBOs unassigned, as alloc_variant leaves them (ir3_shader.c:347-350): ir3_get_driver_ubo takes the next
    // free UBO index for one only when it reads -1 -- zeroed, the constant data's (a module constant table) asserted
    v->const_state->consts_ubo.idx = -1;
    v->const_state->driver_params_ubo.idx = -1;
    v->const_state->primitive_map_ubo.idx = -1;
    v->const_state->primitive_param_ubo.idx = -1;
    // what ir3_shader.c's alloc_variant sets and a hand-built variant must too: the merged register file every gen-6
    // driver compiles for (SP_xS_CTRL_REG0.MERGEDREGS says what the code was allocated for), the IBO counts the
    // dispatch programs into SP_xS_CONFIG, the name, and for a fragment stage the four fs fields it copies from
    // nir->info.fs (ir3_shader.c:322-326): early tests, dual-source colour, framebuffer fetch and its coherence
    v->mergedregs = compiler->gen >= 6;
    v->num_ssbos = nir->info.num_ssbos;
    v->num_ibos = nir->info.num_ssbos + nir->info.num_images;
    v->name = ralloc_strdup(v, nir->info.name);
    if (v->type == MESA_SHADER_FRAGMENT) {
        v->fs.early_fragment_tests = nir->info.fs.early_fragment_tests;
        v->fs.color_is_dual_source = nir->info.fs.color_is_dual_source;
        v->fs.uses_fbfetch_output = nir->info.fs.uses_fbfetch_output;
        v->fs.fbfetch_coherent = nir->info.fs.fbfetch_coherent;
    }
    // A fragment stage in waves of 128 where its registers fit twice (ir3_should_double_threadsize), as turnip lets one
    // (tu_shader.cc's SINGLE_OR_DOUBLE): a variant built by hand has its options zeroed, and zero is IR3_SINGLE_ONLY,
    // which held every fragment stage here to 64. A stage that works across its subgroup keeps 64, the size it was
    // given before
    if (v->type == MESA_SHADER_FRAGMENT && !usesSubgroup(nir)) {
        v->shader_options.api_wavesize = v->shader_options.real_wavesize = IR3_SINGLE_OR_DOUBLE;
    }
    t.shader->variants = v;
    t.shader->variant_count = 1;
    if (nir->info.stage == MESA_SHADER_FRAGMENT && needsQuadHelpers(nir)) nir->info.fs.needs_quad_helper_invocations = true;
    if (ir3_compile_shader_nir(compiler, t.shader, v) != 0) return refuse(why, std::string("ir3 refused ") + t.name());
    phase("ir3_compile_shader_nir");
    {
        std::string name = t.name();
        if (!fixPrefetchSamplers(nir, v, &name, why)) return false;
    }
    t.bin = static_cast<uint32_t*>(ir3_shader_assemble(v));
    if (t.bin == nullptr) return refuse(why, std::string("ir3 compiled ") + t.name() + " and could not assemble it");
    return true;
}

// what a CompiledKernel and a CompiledStage both own around their Kernel
struct KernelHome {
    Kernel& k;
    std::vector<uint32_t>& words;
    std::vector<uint32_t>& immediates;
    std::vector<Resource>& resources;
    std::string& name;
    std::string& listing;
};

// The Kernel, field for field as tools/mesa/ir3-dump.patch writes a fixture (its emit_kernel_fields), the owned
// vectors it points into, the resources as the front end declared them with the instructions' shape beside each, and
// the listing. HIGHEST_SAMPLER is walkTextures' (see numSamp below). The compute-only fields of a vertex or fragment
// stage come out at their zeros / kNoRegid / kNoConstRegid from the same lines, as render.hpp says a Stage's do.
bool fillKernel(Translation& t, const KernelHome& out, uint32_t highestSampler, std::string* why) {
    ir3_shader_variant* v = t.v;
    Kernel& k = out.k;
    const struct ir3_const_state* cs = ir3_const_state(v);
    if (cs->ubo_state.num_enabled > kMaxUboRanges) {
        return refuse(why, std::to_string(cs->ubo_state.num_enabled) + " pushed constant ranges: the Kernel holds " + std::to_string(kMaxUboRanges));
    }
    // ir3's num_samp is BITSET_LAST_BIT(textures_used) + num_images (ir3_compiler_nir.c:5394-5395): the texture count
    // with the images added, never a sampler count. NTEX = NSAMP = num_samp is what Gallium and computerator program,
    // so it is kept; a sampler index at or past it is only reasoned about (ir3_cp.c:586 keeps s# as its own field, so
    // the GPU sees the index whatever NSAMP says) and nothing has measured what NSAMP gates: raise NSAMP to cover the
    // highest sampler named, which costs nothing when, as in every kernel so far, the texture count already covers it.
    uint32_t numSamp = uint32_t(v->num_samp);
    if (k.samplerMask != 0 && highestSampler + 1 > numSamp) numSamp = highestSampler + 1;
    // (a kernel's NTEX is 8 bits and its NSAMP counts the samplers past 31 textures and images: compute.cpp; a draw
    // stage's xS_CONFIG keeps NSAMP = numSamp, and render.cpp refuses one past 31)
    if (numSamp > (v->type == MESA_SHADER_COMPUTE ? 255u : 31u)) {
        return refuse(why, std::string(t.name()) + " counts " + std::to_string(numSamp) + " textures and images: " +
                               (v->type == MESA_SHADER_COMPUTE ? "NTEX holds 255" : "NSAMP holds 31"));
    }
    out.name = t.nir->info.name ? t.nir->info.name : "kernel";
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        Resource::Kind kind = r.kind == AIR_RESOURCE_CONSTANT_BUFFER   ? Resource::kConstantBuffer
                              : r.kind == AIR_RESOURCE_DEVICE_BUFFER   ? Resource::kDeviceBuffer
                              : r.kind == AIR_RESOURCE_THREADGROUP_BUFFER ? Resource::kThreadgroupBuffer
                              : r.kind == AIR_RESOURCE_TEXTURE         ? Resource::kTexture
                              : r.kind == AIR_RESOURCE_IMAGE           ? Resource::kImage
                                                                       : Resource::kSampler;
        Resource res{};
        res.kind = kind; res.index = r.index; res.sizeBytes = r.size; res.read = r.read; res.write = r.write; res.irWrite = r.ir_write;
        res.typeName = r.type_name ? r.type_name : "";
        res.nullTexture = r.null_texture;
        res.inlineSampler = r.inline_sampler;
        if (r.argbuf_set != ~0u) {
            res.argbufSet = r.argbuf_set;
            res.argbufOffset = r.argbuf_whole ? kArgbufWhole : r.argbuf_offset;
        }
        // the shape the instructions address the index with, from the walk; a declared texture no instruction touches
        // keeps its zeros (kTexDimNone), which the dispatch then does not check a binding against
        if ((kind == Resource::kTexture || kind == Resource::kImage) && r.index < kMaxTextureSlots) {
            const KernelTexture& tx = k.textures[r.index];
            if ((kind == Resource::kTexture && tx.kind == kTexSampled) || (kind == Resource::kImage && tx.kind == kTexImage)) {
                res.textureDim = tx.dim;
                res.textureArray = tx.isArray;
                res.element = tx.element;
            }
        }
        // The declaration and the instructions must name the same class. They did not for every half or float image
        // until 29 October: the front end typed a texture write by the call's return type (void, so uint), ir3 emitted
        // stib.b.typed.*.u16/u32 for half and float values, and a typed store converts its source as its type says. The
        // dispatch judges a bound format by the instructions' class, so a disagreement here would refuse the right
        // format or convert the wrong way; it is refused at compile time, naming both.
        uint8_t declared = 0;
        if ((kind == Resource::kTexture || kind == Resource::kImage) && res.textureDim != 0 && declaredElement(res.typeName, &declared) &&
            declared != res.element) {
            static const char* const names[] = {"float", "uint", "int"};
            return refuse(why, out.name + " declares texture " + std::to_string(r.index) + " as " + res.typeName + " but its instructions move " +
                                   names[res.element] + " values through it: the front end's typing of the access is off");
        }
        out.resources.push_back(std::move(res));
    }
    out.words.assign(t.bin, t.bin + v->info.size / 4);
    out.immediates.assign(cs->immediates, cs->immediates + cs->immediates_count);
    // (ARCTURUS_ENGINE_LISTING=0: none -- the disassembly is a fifth of a CoreAnimation stage's compile, and the window
    // server reads no listing)
    static const bool listings = [] { const char* e = getenv("ARCTURUS_ENGINE_LISTING"); return e == nullptr || e[0] != '0'; }();
    if (listings) {
        char* text = nullptr;
        size_t length = 0;
        FILE* f = open_memstream(&text, &length);
        if (f != nullptr) {
            ir3_shader_disasm(v, t.bin, f);
            fclose(f);
            out.listing.assign(text, length);
            free(text);
        }
    }
    k.words = out.words.data();
    k.numWords = uint32_t(out.words.size());
    k.instrlen = v->instrlen;
    k.constlen = v->constlen;
    k.maxReg = v->info.max_reg;
    k.maxHalfReg = v->info.max_half_reg;
    k.doubleThreadsize = v->info.double_threadsize;
    k.mergedRegs = v->mergedregs;
    k.earlyPreamble = v->early_preamble;
    k.branchstackHw = ir3_shader_branchstack_hw(v);
    k.sharedSize = v->shared_size;
    k.pvtmemSize = v->pvtmem_size;
    k.pvtmemPerWave = v->pvtmem_per_wave;
    for (int i = 0; i < 3; i++) k.localSize[i] = v->local_size[i];
    k.localSizeVariable = v->local_size_variable;
    k.localIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
    k.workGroupIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
    k.immediates = out.immediates.empty() ? nullptr : out.immediates.data();
    k.numImmediates = uint32_t(out.immediates.size());
    k.immediatesOffsetVec4 = cs->allocs.max_const_offset_vec4;
    k.driverParamsOffsetVec4 = ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)
                                   ? int32_t(cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4)
                                   : -1;
    k.numUbos = cs->num_ubos;
    k.numSsbos = v->num_ssbos;
    k.ssboUndeclared = 0;
    for (uint32_t slot = 0; slot < k.numSsbos && slot < 32; slot++) {
        bool declared = false;
        for (unsigned i = 0; i < t.info.num_resources; i++) {
            declared |= t.info.resources[i].kind == AIR_RESOURCE_DEVICE_BUFFER && t.info.resources[i].index == slot;
        }
        if (!declared) k.ssboUndeclared |= 1u << slot;
    }
    k.numIbos = v->num_ibos;
    k.numSamp = numSamp;
    for (uint32_t i = 0; i < kMaxUboRanges; i++) {
        if (i < cs->ubo_state.num_enabled) {
            const struct ir3_ubo_range& r = cs->ubo_state.range[i];
            k.uboRanges[i] = KernelUboRange{r.ubo.block, r.offset / 16, r.start / 4, (r.end - r.start) / 4};
        } else {
            k.uboRanges[i] = KernelUboRange{0, 0, 0, 0};
        }
    }
    k.numUboRanges = cs->ubo_state.num_enabled;
    k.numBufs = 0;   // a compiled kernel binds its buffers as SSBOs and UBOs, and reads its grid from the driver params
    for (uint32_t i = 0; i < kMaxBufs; i++) k.bufs[i] = KernelBuf{0, kNoConstRegid};
    k.numwgConstRegid = kNoConstRegid;
    k.constantDataOffset = v->info.constant_data_offset;
    k.constantDataSize = v->constant_data_size;
    k.constantDataUbo = cs->consts_ubo.idx >= 0 ? uint32_t(cs->consts_ubo.idx) + 1 : 0;
    k.name = out.name.c_str();
    k.source = "";
    return true;
}

// --- the vertex and fragment stage ---------------------------------------------------------------------------------------
// The class of each output's declared type, read off the NIR's shader_out variables BEFORE lowering (nir_lower_io
// turns them into store_output intrinsics and ir3's outputs[] then knows a register and a slot, not whether the bits
// were meant as a float or as an integer -- which is what a colour target's format must agree with). The front end
// types a float or half output as a float vector and EVERY integer output as GLSL_TYPE_INT (air_to_nir.c make_io_var:
// uint4 and int4 are both <4 x i32> in LLVM, and it does not read air.arg_type_name for outputs), so the classes are
// float (kElemFloat) and integer (kElemUint, the class of the Uint formats, the only integer formats served). Indexed
// by location: gl_varying_slot for a VS, gl_frag_result for an FS. The same walk is the fixture writer's
// walk_output_classes, and the class travels in StageOutput::pad until render.hpp names the field.
constexpr uint32_t kOutputLocations = 96;
struct OutputClasses {
    uint8_t cls[kOutputLocations] = {};
    bool known[kOutputLocations] = {};
};

// whether a stage writes memory a draw replayed tile by tile would write again: a store or an atomic on a device buffer
// or on global memory, as the front end emits them (images are refused at the link)
bool writesMemoryOf(nir_shader* nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                switch (nir_instr_as_intrinsic(instr)->intrinsic) {
                case nir_intrinsic_store_ssbo: case nir_intrinsic_ssbo_atomic: case nir_intrinsic_ssbo_atomic_swap: case nir_intrinsic_store_global:
                case nir_intrinsic_global_atomic: case nir_intrinsic_global_atomic_swap: case nir_intrinsic_store_deref: {
                    if (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_deref) {
                        nir_deref_instr* d = nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]);
                        if (!nir_deref_mode_may_be(d, nir_var_mem_ssbo | nir_var_mem_global)) break;
                    }
                    return true;
                }
                case nir_intrinsic_deref_atomic: case nir_intrinsic_deref_atomic_swap: {
                    nir_deref_instr* d = nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]);
                    if (nir_deref_mode_may_be(d, nir_var_mem_ssbo | nir_var_mem_global)) return true;
                    break;
                }
                default: break;
                }
            }
        }
    }
    return false;
}

bool walkOutputClasses(nir_shader* nir, OutputClasses& oc, std::string* why) {
    nir_foreach_shader_out_variable(var, nir) {
        unsigned loc = var->data.location;
        if (loc >= kOutputLocations) {
            return refuse(why, std::string(nir->info.name ? nir->info.name : "the function") + " writes an output at location " + std::to_string(loc) +
                                   ", past the " + std::to_string(kOutputLocations) + " the Stage indexes");
        }
        oc.cls[loc] = glsl_type_is_float_16_32_64(glsl_without_array(var->type)) ? kElemFloat : kElemUint;
        oc.known[loc] = true;
    }
    return true;
}

// The fields of render.hpp's Stage after its Kernel, from the variant the way turnip and fd6 read them (the field
// comments in render.hpp name the register each feeds), with the semantics of tools/mesa/ir3-dump.patch's
// emit_stage_fields line for line: compiler_test holds the two to each other field for field. The slot namespaces
// differ by stage -- VARYING_SLOT_POS and FRAG_RESULT_DEPTH are both 0, PSIZ and STENCIL both 1 -- so the vertex-only
// fields are read from a VS only and the fragment-only ones from an FS only, the others staying at a6xx::kRegidNone / 0; a
// sysval lookup (ir3_find_sysval_regid filters on the sysval bit, gl_system_value numbering) is the same for both.
// ir3 places an output at its driver_location (setup_output: outputs[base]), and the front end gives every declared
// output one before NIR has seen which are written, so an output the function never writes (Resident Evil 4's VSGUI
// leaves its TexCoord1 undef) is a hole in the table: zeroed, slot 0, no register. Slot 0 is VARYING_SLOT_POS for a
// vertex stage and FRAG_RESULT_DEPTH for a fragment one, and ir3_find_output_regid takes the first match -- the hole --
// so VSGUI was refused as writing no position. A hole is not an output; these lookups pass over it.
int writtenOutput(const ir3_shader_variant* v, unsigned slot) {
    for (unsigned i = 0; i < v->outputs_count; i++) {
        if (v->outputs[i].slot == slot && v->outputs[i].regid != a6xx::kRegidNone) return int(i);
    }
    return -1;
}

uint32_t writtenOutputRegid(const ir3_shader_variant* v, unsigned slot) {
    const int k = writtenOutput(v, slot);
    return k < 0 ? a6xx::kRegidNone : ir3_get_output_regid(&v->outputs[k]);
}

bool fillStage(Translation& t, const OutputClasses& oc, Stage& s, std::string* why) {
    const ir3_shader_variant* v = t.v;
    const bool vs = v->type == MESA_SHADER_VERTEX;
    s.kind = vs ? kStageVertex : v->type == MESA_SHADER_TESS_EVAL ? kStageTessEval : kStageFragment;
    if (v->inputs_count > kMaxStageInputs) {
        return refuse(why, std::string(t.name()) + " has " + std::to_string(v->inputs_count) + " inputs: the Stage holds " + std::to_string(kMaxStageInputs));
    }
    if (v->outputs_count > kMaxStageOutputs) {
        return refuse(why, std::string(t.name()) + " has " + std::to_string(v->outputs_count) + " outputs: the Stage holds " + std::to_string(kMaxStageOutputs));
    }
    for (unsigned i = 0; i < v->inputs_count; i++) {
        const auto& in = v->inputs[i];
        s.inputs[i] = StageInput{in.slot, in.regid, in.compmask, in.inloc, uint8_t(in.sysval), uint8_t(in.bary), uint8_t(in.flat), uint8_t(in.half)};
    }
    s.numInputs = v->inputs_count;
    s.numOutputs = 0;
    for (unsigned i = 0; i < v->outputs_count; i++) {
        const ir3_shader_output& o = v->outputs[i];
        if (o.regid == a6xx::kRegidNone) continue;   // a hole (writtenOutput), not an output to link
        uint8_t cls = o.slot < kOutputLocations && oc.known[o.slot] ? oc.cls[o.slot] : 0;
        s.outputs[s.numOutputs++] = StageOutput{o.slot, o.regid, uint8_t(o.half), cls};
    }
    // --- a vertex stage ---
    s.numAttributes = 0;
    s.positionRegid = a6xx::kRegidNone;
    s.pointSizeRegid = a6xx::kRegidNone;
    s.writesLayer = s.writesViewport = 0;
    if (vs) {
        for (unsigned i = 0; i < v->inputs_count; i++) {
            if (!v->inputs[i].sysval && v->inputs[i].regid != a6xx::kRegidNone) s.numAttributes++;
        }
        s.positionRegid = writtenOutputRegid(v, VARYING_SLOT_POS);
        s.pointSizeRegid = writtenOutputRegid(v, VARYING_SLOT_PSIZ);
        s.writesLayer = writtenOutput(v, VARYING_SLOT_LAYER) >= 0;
        s.writesViewport = writtenOutput(v, VARYING_SLOT_VIEWPORT) >= 0;
    }
    s.vertexIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID);
    s.instanceIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_INSTANCE_ID);
    s.clipMask = v->clip_mask;
    s.cullMask = v->cull_mask;
    // --- a fragment stage ---
    s.totalIn = v->total_in;
    s.fragCoordRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRAG_COORD);
    s.fragcoordCompmask = v->fragcoord_compmask;
    for (uint32_t i = 0; i < kIjCount; i++) s.ijRegid[i] = ir3_find_sysval_regid(v, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);   // ir3's IJ order
    s.faceRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRONT_FACE);
    s.sampleIdRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_ID);
    s.sampleMaskInRegid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_MASK_IN);
    s.numColorOutputs = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        s.colorRegid[i] = a6xx::kRegidNone;
        s.colorHalf[i] = 0;
        if (!vs) {
            int k = writtenOutput(v, gl_varying_slot(FRAG_RESULT_DATA0 + i));
            if (k >= 0) {
                // ir3_get_output_regid's HALF_REG_ID, split into the two fields
                s.colorRegid[i] = v->outputs[k].regid;
                s.colorHalf[i] = v->outputs[k].half;
                s.numColorOutputs = i + 1;
            }
        }
    }
    s.depthRegid = s.sampleMaskRegid = s.stencilRefRegid = a6xx::kRegidNone;
    if (!vs) {
        s.depthRegid = writtenOutputRegid(v, FRAG_RESULT_DEPTH);
        s.sampleMaskRegid = writtenOutputRegid(v, FRAG_RESULT_SAMPLE_MASK);
        s.stencilRefRegid = writtenOutputRegid(v, FRAG_RESULT_STENCIL);
    }
    s.writesPos = v->writes_pos;
    s.writesSmask = v->writes_smask;
    s.writesStencilref = v->writes_stencilref;
    s.dualSrcBlend = v->dual_src_blend;
    s.hasKill = v->has_kill;
    s.perSamp = v->per_samp;
    s.readsPrimid = v->reads_primid;
    s.fbRead = v->fb_read;
    s.needPixlod = v->need_pixlod;
    s.needFullQuad = v->need_full_quad;
    s.numSamplerPrefetch = v->num_sampler_prefetch;
    for (unsigned i = 0; i < v->num_sampler_prefetch && i < kMaxSamplerPrefetch; i++) {
        const ir3_sampler_prefetch& p = v->sampler_prefetch[i];
        s.prefetch[i] = SamplerPrefetch{p.src, p.samp_id, p.tex_id, p.dst, p.wrmask, p.half_precision, uint8_t(p.tex_opc == OPC_SAM ? 1 : 0),
                                        uint8_t(p.bindless ? 1 : 0)};
    }
    s.prefetchEndOfQuad = v->prefetch_end_of_quad;
    return true;
}

std::string stageName(const CompiledStage& s) {
    return std::string(s.stage.kind == kStageVertex      ? "the vertex stage "
                       : s.stage.kind == kStageTessEval ? "the post-tessellation stage "
                                                        : "the fragment stage ") +
           s.name;
}

// the class a format holds its channels as, in the words the refusal uses
const char* className(uint8_t element) { return element == kElemFloat ? "floats" : "integers"; }

}  // namespace

bool hasCompiler() { return theCompiler() != nullptr; }

std::unique_ptr<CompiledKernel> compileAirOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants) {
    if (theCompiler() == nullptr) {
        refuse(why, "ir3 has no compiler for chip 0x06030500");
        return nullptr;
    }
    Translation t;
    if (!translate(bitcode, size, t, why, constants)) return nullptr;
    if (t.nir->info.stage != MESA_SHADER_COMPUTE) {
        refuse(why, std::string(t.info.entry_point ? t.info.entry_point : "the function") +
                        " is not a compute kernel; a vertex or fragment function goes through compileStage");
        return nullptr;
    }
    // the textures, images and samplers as the instructions address them, before any lowering touches them
    auto out = std::make_unique<CompiledKernel>();
    uint32_t highestSampler = 0;
    if (!walkTextures(t.nir, out->kernel, &highestSampler, why, &t.info)) return nullptr;
    if (!nullTextures(t, out->kernel, false, why)) return nullptr;
    if (!inlineSamplersOf(t, &out->inlineSamplers, why)) return nullptr;
    if (!compileVariant(t, PassOrder::kCompute, why)) return nullptr;
    KernelHome home{out->kernel, out->words, out->immediates, out->resources, out->name, out->listing};
    if (!fillKernel(t, home, highestSampler, why)) return nullptr;
    out->threadgroupBytes = t.info.threadgroup_bytes;
    out->hasThreadgroupArg = t.info.has_threadgroup_arg;
    out->threadgroupArgBase = t.info.threadgroup_arg_base;
    out->numThreadgroupArgs = t.info.num_threadgroup_args;
    out->threadgroupBasesUbo = t.info.threadgroup_bases_ubo;
    out->runtimeAddressBindings.assign(t.info.runtime_address_bindings, t.info.runtime_address_bindings + t.info.num_runtime_addresses);
    return out;
}

namespace {
std::unique_ptr<CompiledStage> compileStageOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                                const KnownBuffer* known, uint32_t fbSamples);
}  // namespace

// A stage compiled as turnip compiles it, unless that spills: ir3's preamble pass hoists what is uniform into a
// prologue run once a draw, and the registers the prologue holds count against every fiber of the stage.
// CoreAnimation's uber shader (fixed_frag_lph_cpf: uniform branches over 102 samples) came out so at the 48 full
// registers the ISA addresses and still spilled to private memory -- 512 bytes a fiber, 144 reloads; without the
// preamble the same function needs 21 registers and spills nothing. A stage that spills is compiled again without
// it, and that one is taken when it spills less.
// Stages compiled before, kept on disk (ARCTURUS_ENGINE_CACHE=DIR): a CoreAnimation uber shader variant takes up to a
// second to compile, and the window server draws nothing while one does -- 66 of them in a minute of use on the
// phone, every time the process starts. A stage is filed under a hash of what made it (the bitcode, the constants,
// IBO_BASE, the known buffer) and of this build (the layout of Stage is written as it lies in memory); what comes
// back is the CompiledStage as it was, its Kernel's pointers set to its own vectors again.
namespace {
struct CacheWriter {
    std::string out;
    void raw(const void* p, size_t n) { out.append(static_cast<const char*>(p), n); }
    void u32(uint32_t v) { raw(&v, 4); }
    void str(const std::string& v) { u32(uint32_t(v.size())); raw(v.data(), v.size()); }
};
struct CacheReader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    bool raw(void* dst, size_t n) {
        if (!ok || size_t(end - p) < n) return ok = false;
        memcpy(dst, p, n);
        p += n;
        return true;
    }
    uint32_t u32() { uint32_t v = 0; raw(&v, 4); return v; }
    // a count of things that take at least LEAST bytes each in what follows: 0, and the file refused, when what is left
    // cannot hold that many (a count is believed only after this: the file may be anyone's, and a vector resized to
    // four billion words is the process gone)
    uint32_t count(size_t least) {
        const uint32_t n = u32();
        if (!ok || uint64_t(n) * least > uint64_t(end - p)) {
            ok = false;
            return 0;
        }
        return n;
    }
    std::string str() {
        uint32_t n = u32();
        if (!ok || size_t(end - p) < n) { ok = false; return {}; }
        std::string v(reinterpret_cast<const char*>(p), n);
        p += n;
        return v;
    }
};
constexpr uint32_t kCacheMagic = 0x53434d48;   // "HMCS"
// What the compiler is, for the cache's key: the Makefile's hash of this file, the driver's headers and the Mesa
// archives linked in (ARCTURUS_ENGINE_CACHE_BUILD), so that a stage compiled before stays good across a rebuild of the
// library that changed nothing of the compiler -- with __DATE__ and __TIME__ every rebuild of the plug-in (any file
// of the core recompiles them all) emptied a cache that var_store had kept across boots, and the window server paid
// its 66 to 103 first compiles again. Without the define, the old key: a build is its own.
#ifdef ARCTURUS_ENGINE_CACHE_BUILD
const char* const kCacheBuild = ARCTURUS_ENGINE_CACHE_BUILD;
#else
const char* const kCacheBuild = __DATE__ " " __TIME__;
#endif

// This build's generation of the cache: a hash of kCacheBuild and the layout of Stage, the first part of every stage's
// file name. A stage compiled by another build can never be found again (its name mixes that build in), and with no
// sign of it in the name it was never taken away either: /private/var/db/arcturus-engine-cache came to 6750 stages of 18
// builds, 116 MB of the memory /private/var lives in (26.11), where this build's were some 2000. With the generation
// first, stageCachePrune takes the others away.
static uint32_t stageCacheGeneration() {
    static uint32_t g = 0;
    if (g == 0) {
        uint32_t h = 2166136261u;
        auto mix = [&](const void* p, size_t n) {
            for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 16777619u;
        };
        const uint32_t layout[2] = {uint32_t(sizeof(Stage)), uint32_t(sizeof(Kernel))};
        mix(kCacheBuild, strlen(kCacheBuild));
        mix(layout, sizeof(layout));
        g = h | 1;
    }
    return g;
}

// The file name of a stage in the cache (no directory), "" when no cache is configured: the writable directory
// ARCTURUS_ENGINE_CACHE, and the read-only ones ARCTURUS_ENGINE_CACHE_SEED (':' between them) -- stages compiled on an
// earlier boot and put into the system image, looked in after the writable one and never written.
std::string stageCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known,
                           uint32_t fbSamples) {
    const char* dir = getenv("ARCTURUS_ENGINE_CACHE");
    const char* seed = getenv("ARCTURUS_ENGINE_CACHE_SEED");
    if ((dir == nullptr || dir[0] == 0) && (seed == nullptr || seed[0] == 0)) return {};
    uint64_t h[2] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull};
    auto mix = [&](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t b = static_cast<const uint8_t*>(p)[i];
            h[0] = (h[0] ^ b) * 0x100000001b3ull;
            h[1] = (h[1] ^ b) * 0x1000193ull + (h[1] >> 29);
        }
    };
    const uint32_t layout[3] = {uint32_t(sizeof(Stage)), uint32_t(sizeof(Kernel)), iboBase};
    mix(kCacheBuild, strlen(kCacheBuild));
    mix(layout, sizeof(layout));
    mix(bitcode, size);
    // (a multisample target's fetch is another stage; a single-sample one's name is as it always was)
    if (fbSamples > 1) {
        static const char tag[] = "fbSamples";
        mix(tag, sizeof(tag));
        mix(&fbSamples, sizeof(fbSamples));
    }
    for (const LinkedFunction& l : tLinked) {
        mix(l.name.data(), l.name.size() + 1);
        mix(l.bitcode.data(), l.bitcode.size());
    }
    for (const FunctionConstant& c : constants) {
        mix(&c.index, sizeof(c.index));
        mix(&c.bits, sizeof(c.bits));
        mix(c.more, sizeof(c.more));
    }
    if (known != nullptr) {
        mix(&known->binding, sizeof(known->binding));
        if (known->fold.empty()) {
            mix(known->bytes.data(), known->bytes.size());
        } else {
            // the known bytes alone, and which they are: stages that differ in the others are one stage
            static const char tag[] = "fold";
            mix(tag, sizeof(tag));
            mix(known->fold.data(), known->fold.size());
            for (size_t i = 0; i < known->bytes.size(); i++) {
                const uint8_t b = i < known->fold.size() && known->fold[i] != 0 ? known->bytes[i] : 0;
                mix(&b, 1);
            }
        }
    }
    char name[80];
    snprintf(name, sizeof(name), "/%08x-%016llx%016llx.stage", stageCacheGeneration(), (unsigned long long)h[0], (unsigned long long)h[1]);
    return name;
}

// the writable cache's path for NAME, "" when there is none
std::string stageCacheWritable(const std::string& name) {
    const char* dir = getenv("ARCTURUS_ENGINE_CACHE");
    if (dir == nullptr || dir[0] == 0 || name.empty()) return {};
    return std::string(dir) + name;
}

void stageCacheSave(const std::string& path, const CompiledStage& s) {
    CacheWriter w;
    w.u32(kCacheMagic);
    w.raw(&s.stage, sizeof(s.stage));
    w.u32(uint32_t(s.words.size()));
    w.raw(s.words.data(), s.words.size() * 4);
    w.u32(uint32_t(s.immediates.size()));
    w.raw(s.immediates.data(), s.immediates.size() * 4);
    w.u32(uint32_t(s.resources.size()));
    for (const Resource& r : s.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        const uint8_t flags[8] = {r.read, r.write, r.irWrite, r.textureDim, r.textureArray, r.element, r.nullTexture, r.inlineSampler};
        w.raw(flags, sizeof(flags));
        w.str(r.typeName);
        w.u32(r.argbufSet);
        w.u32(r.argbufOffset);
    }
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    w.u32(uint32_t(s.inlineSamplers.size()));
    for (const auto& is : s.inlineSamplers) {
        w.u32(is.first);
        w.raw(&is.second, sizeof(is.second));
    }
    w.u32(s.iboBase);
    w.u32(s.writesMemory ? 1 : 0);
    w.str(s.name);
    w.str(s.listing);
    // (a name of this thread's own: two threads may compile the same stage at once, and each renames whole files)
    const std::string tmp = path + "." + std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return;
    const bool written = fwrite(w.out.data(), 1, w.out.size(), f) == w.out.size();
    fclose(f);
    if (!written || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
}

// whether a stage read back holds to what compileStage's own fills refuse past (fillKernel, fillStage) and to what
// the draw then indexes by its counts: a file that does not is compiled again, not believed
bool stageWithinLimits(const CompiledStage& c) {
    const Stage& s = c.stage;
    const Kernel& k = s.k;
    const uint64_t bytes = 4ull * c.words.size();
    return s.kind <= kStageFragment && s.numInputs <= kMaxStageInputs && s.numOutputs <= kMaxStageOutputs &&
           s.numColorOutputs <= kMaxColorOutputs && s.numSamplerPrefetch <= kMaxSamplerPrefetch && k.numUboRanges <= kMaxUboRanges &&
           k.numTextureSlots <= kMaxTextureSlots && k.numBufs <= kMaxBufs && 128ull * k.instrlen <= bytes &&
           k.constantDataOffset % 4 == 0 && uint64_t(k.constantDataOffset) + k.constantDataSize <= bytes;
}

// TRUSTED: a read-only seed of the system image's. A file of the writable cache is taken only when it is this user's or
// root's and no one else may write it: the directory is the process's own, but one made by an older build was open to all.
std::unique_ptr<CompiledStage> stageCacheLoad(const std::string& path, bool trusted) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return nullptr;
    struct stat st;
    if (!trusted && (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
                     (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
        fclose(f);
        return nullptr;
    }
    std::string data;
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data.append(chunk, n);
    fclose(f);
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    auto s = std::make_unique<CompiledStage>();
    if (r.u32() != kCacheMagic || !r.raw(&s->stage, sizeof(s->stage))) return nullptr;
    s->words.resize(r.count(4));
    r.raw(s->words.data(), s->words.size() * 4);
    s->immediates.resize(r.count(4));
    r.raw(s->immediates.data(), s->immediates.size() * 4);
    s->resources.resize(r.count(4 * 3 + 8 + 4 + 4 * 2));   // (kind, index, size, the flags, the type's name, the set and offset)
    for (Resource& res : s->resources) {
        res.kind = Resource::Kind(r.u32());
        res.index = r.u32();
        res.sizeBytes = r.u32();
        uint8_t flags[8] = {};
        r.raw(flags, sizeof(flags));
        res.read = flags[0], res.write = flags[1], res.irWrite = flags[2], res.textureDim = flags[3];
        res.textureArray = flags[4], res.element = flags[5], res.nullTexture = flags[6], res.inlineSampler = flags[7];
        res.typeName = r.str();
        res.argbufSet = r.u32();
        res.argbufOffset = r.u32();
    }
    s->varyingNames.resize(r.count(4));
    for (std::string& v : s->varyingNames) v = r.str();
    s->inlineSamplers.resize(r.count(4 + sizeof(Sampler)));
    for (auto& is : s->inlineSamplers) {
        is.first = r.u32();
        r.raw(&is.second, sizeof(is.second));
    }
    s->iboBase = r.u32();
    s->writesMemory = r.u32() != 0;
    s->name = r.str();
    s->listing = r.str();
    if (!r.ok || r.p != r.end) return nullptr;
    s->stage.k.words = s->words.data();
    s->stage.k.numWords = uint32_t(s->words.size());
    s->stage.k.immediates = s->immediates.empty() ? nullptr : s->immediates.data();
    s->stage.k.numImmediates = uint32_t(s->immediates.size());
    s->stage.k.name = s->name.c_str();
    s->stage.k.source = "";
    if (!stageWithinLimits(*s)) return nullptr;
    return s;
}
}  // namespace

std::string stageCacheFileName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known,
                               uint32_t fbSamples) {
    return stageCacheName(bitcode, size, constants, iboBase, known, fbSamples);
}

bool knownBufferControlBytes(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t binding, size_t length,
                             std::vector<uint8_t>* mask, std::string* why) {
    if (theCompiler() == nullptr) return refuse(why, "ir3 has no compiler for chip 0x06030500");
    // the function's NIR as a specialisation starts from (the kept translation of the module), nothing folded
    KnownBuffer none;
    none.binding = binding;
    none.bytes.assign(length, 0);
    none.fold.assign(length, 0);
    Translation t;
    if (!translate(bitcode, size, t, why, constants, &none)) return false;
    mask->assign(length, 0);
    std::vector<nir_def*> work;
    std::set<nir_def*> seen;
    auto want = [&](nir_src& src) {
        if (seen.insert(src.ssa).second) work.push_back(src.ssa);
    };
    nir_foreach_function_impl(impl, t.nir) {
        nir_foreach_block(block, impl) {
            // what a branch or a loop's exit is decided by
            if (nir_if* branch = nir_block_get_following_if(block)) want(branch->condition);
            // what a memory access's address is computed from (an offset into the buffer itself among them)
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                switch (in->intrinsic) {
                case nir_intrinsic_load_ubo:
                case nir_intrinsic_load_ssbo:
                    want(in->src[0]);
                    want(in->src[1]);
                    break;
                case nir_intrinsic_store_ssbo:
                    want(in->src[1]);
                    want(in->src[2]);
                    break;
                case nir_intrinsic_load_global:
                case nir_intrinsic_load_scratch:
                    want(in->src[0]);
                    break;
                case nir_intrinsic_store_global:
                case nir_intrinsic_store_scratch:
                    want(in->src[1]);
                    break;
                default:
                    break;
                }
            }
        }
    }
    // back through the arithmetic and the phis to the buffer's reads
    while (!work.empty()) {
        nir_def* def = work.back();
        work.pop_back();
        nir_instr* parent = def->parent_instr;
        if (parent->type == nir_instr_type_alu) {
            nir_alu_instr* alu = nir_instr_as_alu(parent);
            for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) want(alu->src[i].src);
        } else if (parent->type == nir_instr_type_phi) {
            nir_foreach_phi_src(ps, nir_instr_as_phi(parent)) want(ps->src);
        } else if (parent->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr* in = nir_instr_as_intrinsic(parent);
            if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) != binding) continue;
            if (!nir_src_is_const(in->src[1])) continue;   // (its offset is wanted already: a memory access's address)
            const uint64_t at = nir_src_as_uint(in->src[1]), n = uint64_t(in->def.num_components) * (in->def.bit_size / 8);
            for (uint64_t i = at; i < at + n && i < length; i++) (*mask)[i] = 1;
        }
    }
    return true;
}

const char* compilerBuild() { return kCacheBuild; }
uint32_t stageCacheGen() { return stageCacheGeneration(); }

// Every stage of the writable cache (ARCTURUS_ENGINE_CACHE) that is not of this build's generation, taken away: those of
// other builds, and those named before the generation was in the name. How many went.
unsigned stageCachePrune() {
    const char* dir = getenv("ARCTURUS_ENGINE_CACHE");
    if (dir == nullptr || dir[0] == 0) return 0;
    DIR* d = opendir(dir);
    if (d == nullptr) return 0;
    char mine[16];
    snprintf(mine, sizeof(mine), "%08x-", stageCacheGeneration());
    unsigned gone = 0;
    while (struct dirent* e = readdir(d)) {
        const size_t n = strlen(e->d_name);
        const bool isCacheFile = (n >= 6 && strcmp(e->d_name + n - 6, ".stage") == 0) ||
                                 (n >= 7 && strcmp(e->d_name + n - 7, ".kernel") == 0);
        if (!isCacheFile || strncmp(e->d_name, mine, 9) == 0) continue;
        const std::string path = std::string(dir) + "/" + e->d_name;
        if (unlink(path.c_str()) == 0) gone++;
    }
    closedir(d);
    return gone;
}

std::unique_ptr<CompiledStage> cloneStage(const CompiledStage& src) {
    auto s = std::make_unique<CompiledStage>(src);
    s->stage.k.words = s->words.data();
    s->stage.k.numWords = uint32_t(s->words.size());
    s->stage.k.immediates = s->immediates.empty() ? nullptr : s->immediates.data();
    s->stage.k.numImmediates = uint32_t(s->immediates.size());
    s->stage.k.name = s->name.c_str();
    s->stage.k.source = "";
    return s;
}

struct StageMemEntry {
    std::string path;
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;
    std::shared_ptr<const CompiledStage> stage;
};

struct StageMemCache {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<std::string, StageMemEntry> mem;
    std::unordered_set<std::string> inFlight;
};

StageMemCache& stageMemCache() {
    static StageMemCache* c = new StageMemCache();
    return *c;
}

bool statStageFile(const std::string& path, off_t* size, time_t* mtimeSec, long* mtimeNsec) {
    struct stat st;
    if (path.empty() || stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    *size = st.st_size;
    *mtimeSec = st.st_mtime;
#if defined(__APPLE__)
    *mtimeNsec = st.st_mtimespec.tv_nsec;
#else
    *mtimeNsec = st.st_mtim.tv_nsec;
#endif
    return true;
}

std::string stageMemKey(const std::string& dir, const std::string& name) {
    return dir + name;
}

std::unique_ptr<CompiledStage> lookupStageMem(const std::string& fullPath) {
    if (fullPath.empty()) return nullptr;
    off_t sz = 0;
    time_t sec = 0;
    long nsec = 0;
    if (!statStageFile(fullPath, &sz, &sec, &nsec)) return nullptr;
    std::lock_guard<std::mutex> lk(stageMemCache().mu);
    auto it = stageMemCache().mem.find(fullPath);
    if (it == stageMemCache().mem.end()) return nullptr;
    if (it->second.size == sz && it->second.mtimeSec == sec && it->second.mtimeNsec == nsec && it->second.stage != nullptr) {
        return cloneStage(*it->second.stage);
    }
    stageMemCache().mem.erase(it);
    return nullptr;
}

void storeStageMem(const std::string& fullPath, const std::shared_ptr<const CompiledStage>& stage) {
    if (fullPath.empty() || stage == nullptr) return;
    off_t sz = 0;
    time_t sec = 0;
    long nsec = 0;
    if (!statStageFile(fullPath, &sz, &sec, &nsec)) return;
    StageMemCache& c = stageMemCache();
    std::lock_guard<std::mutex> lk(c.mu);
    if (c.mem.size() >= 1024 && c.mem.find(fullPath) == c.mem.end()) c.mem.clear();
    c.mem[fullPath] = StageMemEntry{fullPath, sz, sec, nsec, stage};
}

std::unique_ptr<CompiledStage> compileStageCachedInto(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase,
                                                      const KnownBuffer* known, uint32_t fbSamples, std::string* hitPath) {
    if (theCompiler() == nullptr) return nullptr;
    const std::string name = stageCacheName(bitcode, size, constants, iboBase, known, fbSamples);
    const std::string cached = stageCacheWritable(name);
    if (!cached.empty()) {
        if (std::unique_ptr<CompiledStage> s = lookupStageMem(cached)) {
            if (hitPath != nullptr) *hitPath = cached;
            return s;
        }
        if (std::unique_ptr<CompiledStage> s = stageCacheLoad(cached, false)) {
            storeStageMem(cached, std::make_shared<const CompiledStage>(*cloneStage(*s)));
            if (hitPath != nullptr) *hitPath = cached;
            return s;
        }
    }
    if (!name.empty()) {
        const char* seed = getenv("ARCTURUS_ENGINE_CACHE_SEED");
        for (const char* p = seed; p != nullptr && *p != 0;) {
            const char* colon = strchr(p, ':');
            const std::string dir(p, colon != nullptr ? size_t(colon - p) : strlen(p));
            p = colon != nullptr ? colon + 1 : nullptr;
            if (dir.empty()) continue;
            const std::string full = stageMemKey(dir, name);
            if (std::unique_ptr<CompiledStage> s = lookupStageMem(full)) {
                if (hitPath != nullptr) *hitPath = full;
                return s;
            }
            if (std::unique_ptr<CompiledStage> s = stageCacheLoad(full, true)) {
                storeStageMem(full, std::make_shared<const CompiledStage>(*cloneStage(*s)));
                if (hitPath != nullptr) *hitPath = full;
                return s;
            }
        }
    }
    return nullptr;
}

std::unique_ptr<CompiledStage> compileStageCached(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase,
                                                 const KnownBuffer* known, uint32_t fbSamples) {
    return compileStageCachedInto(bitcode, size, constants, iboBase, known, fbSamples, nullptr);
}

std::unique_ptr<CompiledStage> compileStage(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                           const KnownBuffer* known, uint32_t fbSamples) {
    if (theCompiler() == nullptr) {
        refuse(why, "ir3 has no compiler for chip 0x06030500");
        return nullptr;
    }
    // (said as it returns, found or compiled: the boot screen's bar)
    struct LookedUp {
        ~LookedUp() {
            if (stageLookedUp != nullptr) stageLookedUp();
        }
    } lookedUp;
    if (std::unique_ptr<CompiledStage> s = compileStageCached(bitcode, size, constants, iboBase, known, fbSamples)) return s;
    const std::string name = stageCacheName(bitcode, size, constants, iboBase, known, fbSamples);
    const std::string cached = stageCacheWritable(name);
    // Deduplicate concurrent compiles of the identical specialization key across pipelines while still respecting
    // disk/seed changes cleanly via cached path validation.
    bool enteredInFlight = false;
    if (!name.empty()) {
        StageMemCache& c = stageMemCache();
        std::unique_lock<std::mutex> lk(c.mu);
        while (c.inFlight.count(name) != 0) {
            c.cv.wait(lk);
            lk.unlock();
            if (std::unique_ptr<CompiledStage> s = compileStageCached(bitcode, size, constants, iboBase, known, fbSamples)) return s;
            lk.lock();
        }
        c.inFlight.insert(name);
        enteredInFlight = true;
    }
    struct InFlightGuard {
        std::string key;
        bool active;
        ~InFlightGuard() {
            if (!active) return;
            StageMemCache& c = stageMemCache();
            {
                std::lock_guard<std::mutex> lk(c.mu);
                c.inFlight.erase(key);
            }
            c.cv.notify_all();
        }
    } guard{name, enteredInFlight};

    std::unique_ptr<CompiledStage> with = compileStageOnce(bitcode, size, why, constants, iboBase, known, fbSamples);
    const bool tryWithoutPreamble = with != nullptr && with->stage.k.pvtmemSize != 0 && theCompiler()->has_preamble;
    std::unique_ptr<CompiledStage> chosen;
    if (!tryWithoutPreamble) {
        chosen = std::move(with);
    } else {
        theCompiler()->has_preamble = false;
        std::string whyNot;
        std::unique_ptr<CompiledStage> without = compileStageOnce(bitcode, size, &whyNot, constants, iboBase, known, fbSamples);
        theCompiler()->has_preamble = true;
        chosen = without != nullptr && preferWithoutPreamble(with->stage.k, without->stage.k) ? std::move(without) : std::move(with);
    }
    if (chosen != nullptr && !cached.empty()) {
        stageCacheSave(cached, *chosen);
        storeStageMem(cached, std::make_shared<const CompiledStage>(*cloneStage(*chosen)));
    }
    return chosen;
}

namespace {
constexpr uint32_t kKernelCacheMagic = 0x4b434d48;   // "HMCK"

// Deterministic .kernel cache filename keyed on compiler build, kernel ABI layout, AIR bitcode, constants, and stageIn.
std::string kernelCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, const KernelStageInput* stageIn) {
    uint64_t h[2] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull};
    auto mix = [&](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t b = static_cast<const uint8_t*>(p)[i];
            h[0] = (h[0] ^ b) * 0x100000001b3ull;
            h[1] = (h[1] ^ b) * 0x1000193ull + (h[1] >> 29);
        }
    };
    const uint32_t layout[2] = {uint32_t(sizeof(CompiledKernel)), uint32_t(sizeof(Kernel))};
    mix(kCacheBuild, strlen(kCacheBuild));
    mix(layout, sizeof(layout));
    mix(bitcode, size);
    for (const FunctionConstant& c : constants) {
        mix(&c.index, sizeof(c.index));
        mix(&c.bits, sizeof(c.bits));
        mix(c.more, sizeof(c.more));
    }
    if (stageIn != nullptr) {
        static const char tag[] = "stageIn";
        mix(tag, sizeof(tag));
        mix(&stageIn->indexType, sizeof(stageIn->indexType));
        mix(&stageIn->indexBufferIndex, sizeof(stageIn->indexBufferIndex));
        const uint32_t na = uint32_t(stageIn->attributes.size()), nl = uint32_t(stageIn->layouts.size());
        mix(&na, sizeof(na));
        if (!stageIn->attributes.empty()) mix(stageIn->attributes.data(), stageIn->attributes.size() * sizeof(KernelStageInput::Attribute));
        mix(&nl, sizeof(nl));
        if (!stageIn->layouts.empty()) mix(stageIn->layouts.data(), stageIn->layouts.size() * sizeof(KernelStageInput::Layout));
    }
    char name[80];
    snprintf(name, sizeof(name), "/%08x-%016llx%016llx.kernel", stageCacheGeneration(), (unsigned long long)h[0], (unsigned long long)h[1]);
    return name;
}

// Clone a CompiledKernel and rebind internal Kernel pointers to the clone's vectors.
std::unique_ptr<CompiledKernel> cloneKernel(const CompiledKernel& src) {
    auto k = std::make_unique<CompiledKernel>(src);
    k->kernel.words = k->words.data();
    k->kernel.numWords = uint32_t(k->words.size());
    k->kernel.immediates = k->immediates.empty() ? nullptr : k->immediates.data();
    k->kernel.numImmediates = uint32_t(k->immediates.size());
    k->kernel.name = k->name.c_str();
    k->kernel.source = "";
    return k;
}

// Validate cached kernel bounds before trusting deserialized register/table counts.
bool kernelWithinLimits(const CompiledKernel& c) {
    const Kernel& k = c.kernel;
    const uint64_t bytes = 4ull * c.words.size();
    return k.numUboRanges <= kMaxUboRanges && k.numTextureSlots <= kMaxTextureSlots && k.numBufs <= kMaxBufs &&
           128ull * k.instrlen <= bytes && k.constantDataOffset % 4 == 0 && uint64_t(k.constantDataOffset) + k.constantDataSize <= bytes;
}

// Atomically serialize a compiled compute kernel to disk for cross-boot reuse.
void kernelCacheSave(const std::string& path, const CompiledKernel& k) {
    if (path.empty()) return;
    CacheWriter w;
    w.u32(kKernelCacheMagic);
    w.raw(&k.kernel, sizeof(k.kernel));
    w.u32(uint32_t(k.words.size()));
    w.raw(k.words.data(), k.words.size() * 4);
    w.u32(uint32_t(k.immediates.size()));
    w.raw(k.immediates.data(), k.immediates.size() * 4);
    w.u32(uint32_t(k.resources.size()));
    for (const Resource& r : k.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        const uint8_t flags[8] = {r.read, r.write, r.irWrite, r.textureDim, r.textureArray, r.element, r.nullTexture, r.inlineSampler};
        w.raw(flags, sizeof(flags));
        w.str(r.typeName);
        w.u32(r.argbufSet);
        w.u32(r.argbufOffset);
    }
    w.u32(uint32_t(k.inlineSamplers.size()));
    for (const auto& is : k.inlineSamplers) {
        w.u32(is.first);
        w.raw(&is.second, sizeof(is.second));
    }
    w.u32(k.threadgroupBytes);
    w.u32(k.hasThreadgroupArg ? 1 : 0);
    w.u32(k.threadgroupArgBase);
    w.u32(k.numThreadgroupArgs);
    w.u32(k.threadgroupBasesUbo);
    w.u32(uint32_t(k.runtimeAddressBindings.size()));
    if (!k.runtimeAddressBindings.empty()) w.raw(k.runtimeAddressBindings.data(), k.runtimeAddressBindings.size() * 4);
    w.str(k.name);
    w.str(k.listing);
    const std::string tmp = path + "." + std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return;
    const bool written = fwrite(w.out.data(), 1, w.out.size(), f) == w.out.size();
    fclose(f);
    if (!written || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
}

// Deserialize and bounds-check a cached compute kernel from writable cache or read-only seed.
std::unique_ptr<CompiledKernel> kernelCacheLoad(const std::string& path, bool trusted) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return nullptr;
    struct stat st;
    if (!trusted && (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
                     (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
        fclose(f);
        return nullptr;
    }
    std::string data;
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data.append(chunk, n);
    fclose(f);
    CacheReader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    auto k = std::make_unique<CompiledKernel>();
    if (r.u32() != kKernelCacheMagic || !r.raw(&k->kernel, sizeof(k->kernel))) return nullptr;
    k->words.resize(r.count(4));
    r.raw(k->words.data(), k->words.size() * 4);
    k->immediates.resize(r.count(4));
    r.raw(k->immediates.data(), k->immediates.size() * 4);
    k->resources.resize(r.count(4 * 3 + 8 + 4 + 4 * 2));
    for (Resource& res : k->resources) {
        res.kind = Resource::Kind(r.u32());
        res.index = r.u32();
        res.sizeBytes = r.u32();
        uint8_t flags[8] = {};
        r.raw(flags, sizeof(flags));
        res.read = flags[0], res.write = flags[1], res.irWrite = flags[2], res.textureDim = flags[3];
        res.textureArray = flags[4], res.element = flags[5], res.nullTexture = flags[6], res.inlineSampler = flags[7];
        res.typeName = r.str();
        res.argbufSet = r.u32();
        res.argbufOffset = r.u32();
    }
    k->inlineSamplers.resize(r.count(4 + sizeof(Sampler)));
    for (auto& is : k->inlineSamplers) {
        is.first = r.u32();
        r.raw(&is.second, sizeof(is.second));
    }
    k->threadgroupBytes = r.u32();
    k->hasThreadgroupArg = r.u32() != 0;
    k->threadgroupArgBase = r.u32();
    k->numThreadgroupArgs = r.u32();
    k->threadgroupBasesUbo = r.u32();
    k->runtimeAddressBindings.resize(r.count(4));
    if (!k->runtimeAddressBindings.empty()) r.raw(k->runtimeAddressBindings.data(), k->runtimeAddressBindings.size() * 4);
    k->name = r.str();
    k->listing = r.str();
    if (!r.ok || r.p != r.end) return nullptr;
    k->kernel.words = k->words.data();
    k->kernel.numWords = uint32_t(k->words.size());
    k->kernel.immediates = k->immediates.empty() ? nullptr : k->immediates.data();
    k->kernel.numImmediates = uint32_t(k->immediates.size());
    k->kernel.name = k->name.c_str();
    k->kernel.source = "";
    if (!kernelWithinLimits(*k)) return nullptr;
    return k;
}

struct KernelMemCache {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<std::string, std::shared_ptr<const CompiledKernel>> mem;
    std::unordered_set<std::string> inFlight;
};

KernelMemCache& kernelMemCache() {
    static KernelMemCache* c = new KernelMemCache();
    return *c;
}

std::unique_ptr<CompiledKernel> lookupKernelCached(const std::string& name) {
    if (name.empty()) return nullptr;
    {
        std::lock_guard<std::mutex> lk(kernelMemCache().mu);
        auto it = kernelMemCache().mem.find(name);
        if (it != kernelMemCache().mem.end() && it->second != nullptr) return cloneKernel(*it->second);
    }
    auto store = [&](const std::shared_ptr<const CompiledKernel>& k) {
        KernelMemCache& c = kernelMemCache();
        std::lock_guard<std::mutex> lk(c.mu);
        if (c.mem.size() >= 1024 && c.mem.find(name) == c.mem.end()) c.mem.clear();
        c.mem[name] = k;
    };
    const std::string cached = stageCacheWritable(name);
    if (!cached.empty()) {
        if (std::unique_ptr<CompiledKernel> k = kernelCacheLoad(cached, false)) {
            store(std::make_shared<const CompiledKernel>(*cloneKernel(*k)));
            return k;
        }
    }
    const char* seed = getenv("ARCTURUS_ENGINE_CACHE_SEED");
    for (const char* p = seed; p != nullptr && *p != 0;) {
        const char* colon = strchr(p, ':');
        const std::string dir(p, colon != nullptr ? size_t(colon - p) : strlen(p));
        p = colon != nullptr ? colon + 1 : nullptr;
        if (dir.empty()) continue;
        if (std::unique_ptr<CompiledKernel> k = kernelCacheLoad(dir + name, true)) {
            store(std::make_shared<const CompiledKernel>(*cloneKernel(*k)));
            return k;
        }
    }
    return nullptr;
}
}  // namespace

std::unique_ptr<CompiledKernel> compileAir(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants) {
    if (theCompiler() == nullptr) {
        refuse(why, "ir3 has no compiler for chip 0x06030500");
        return nullptr;
    }
    const std::string name = kernelCacheName(bitcode, size, constants, tStageIn);
    if (std::unique_ptr<CompiledKernel> k = lookupKernelCached(name)) return k;
    bool enteredInFlight = false;
    {
        KernelMemCache& c = kernelMemCache();
        std::unique_lock<std::mutex> lk(c.mu);
        while (c.inFlight.count(name) != 0) {
            c.cv.wait(lk);
            lk.unlock();
            if (std::unique_ptr<CompiledKernel> k = lookupKernelCached(name)) return k;
            lk.lock();
        }
        c.inFlight.insert(name);
        enteredInFlight = true;
    }
    struct InFlightGuard {
        std::string key;
        bool active;
        ~InFlightGuard() {
            if (!active) return;
            KernelMemCache& c = kernelMemCache();
            {
                std::lock_guard<std::mutex> lk(c.mu);
                c.inFlight.erase(key);
            }
            c.cv.notify_all();
        }
    } guard{name, enteredInFlight};

    std::unique_ptr<CompiledKernel> out = compileAirOnce(bitcode, size, why, constants);
    if (out != nullptr) {
        const std::string cached = stageCacheWritable(name);
        if (!cached.empty()) kernelCacheSave(cached, *out);
        KernelMemCache& c = kernelMemCache();
        std::lock_guard<std::mutex> lk(c.mu);
        if (c.mem.size() >= 1024 && c.mem.find(name) == c.mem.end()) c.mem.clear();
        c.mem[name] = std::make_shared<const CompiledKernel>(*cloneKernel(*out));
    }
    return out;
}



namespace {
std::unique_ptr<CompiledStage> compileStageOnce(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants, uint32_t iboBase,
                                                const KnownBuffer* known, uint32_t fbSamples) {
    Translation t;
    t.fbSamples = fbSamples;
    if (!translate(bitcode, size, t, why, constants, known)) return nullptr;
    // the stage is the module's named metadata (air.vertex / air.fragment / air.kernel: air_to_nir.c module_stage)
    const std::string name = t.info.entry_point ? t.info.entry_point : "the function";
    switch (t.nir->info.stage) {
    case MESA_SHADER_VERTEX:
    case MESA_SHADER_FRAGMENT:
    case MESA_SHADER_TESS_EVAL:   // a post-tessellation vertex function: compiled; no draw takes it (render.hpp: kStageTessEval)
        break;
    case MESA_SHADER_COMPUTE:
    case MESA_SHADER_KERNEL:
        refuse(why, name + " is a kernel: use compileAir");
        return nullptr;
    case MESA_SHADER_NONE:
        refuse(why, name + " is an air.visible function, not a vertex or fragment stage");
        return nullptr;
    default:
        refuse(why, name + " is a " + gl_shader_stage_name(t.nir->info.stage) + " shader: only vertex and fragment stages are compiled here");
        return nullptr;
    }
    auto out = std::make_unique<CompiledStage>();
    // read off the NIR before any lowering touches it: the textures the instructions address and the outputs' classes
    uint32_t highestSampler = 0;
    if (!walkTextures(t.nir, out->stage.k, &highestSampler, why)) return nullptr;
    OutputClasses classes;
    if (!walkOutputClasses(t.nir, classes, why)) return nullptr;
    out->writesMemory = writesMemoryOf(t.nir);
    if (!nullTextures(t, out->stage.k, true, why)) return nullptr;
    if (!inlineSamplersOf(t, &out->inlineSamplers, why)) return nullptr;
    // a fragment stage's device buffers past the vertex stage's in the one IBO table: every SSBO index the front end
    // emitted plus IBO_BASE, and ir3's count of them (num_ssbos, the table's extent) as far again
    if (iboBase != 0 && t.nir->info.stage == MESA_SHADER_FRAGMENT && t.nir->info.num_ssbos != 0) {
        nir_shader_intrinsics_pass(t.nir, shiftSsbo, nir_metadata_control_flow, &iboBase);
        t.nir->info.num_ssbos += iboBase;
        out->iboBase = iboBase;
    }
    phase("walks before lowering");
    if (!compileVariant(t, PassOrder::kGraphics, why)) return nullptr;
    phase("compileVariant (NIR, ir3)");
    KernelHome home{out->stage.k, out->words, out->immediates, out->resources, out->name, out->listing};
    if (!fillKernel(t, home, highestSampler, why)) return nullptr;
    if (!fillStage(t, classes, out->stage, why)) return nullptr;
    phase("fillKernel, fillStage");
    // the fetch slots lowerFbRead made: sampled 2D floats the draw fills with the targets (2D multisample ones, read a
    // sample at a time, for a multisample target), and a stage that reads its targets (the barrier before its draws keys
    // on fbRead, which ir3 no longer sees: it has no txf_ms_fb left)
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (t.fbTargets[i] == 0) continue;
        KernelTexture& kt = out->stage.k.textures[i];
        kt = KernelTexture{};
        kt.kind = kTexSampled;
        kt.dim = t.fbSamples > 1 ? kTexDimMS : kTexDim2D;
        kt.element = kElemFloat;
        kt.read = 1;
        kt.fbTarget = t.fbTargets[i];
        out->stage.k.numTextureSlots = std::max(out->stage.k.numTextureSlots, i + 1);
        out->stage.fbRead = 1;
    }
    // The varyings' names, VAR0 first. The front end records the VERTEX side as the mangled string after the
    // air.vertex_output key ("generated(5colorDv4_f)", air_to_nir.c:2571-2573) and the FRAGMENT side as air.arg_name
    // ("color", :2499-2511) -- two different strings for one varying, and air_shader_info has no field for the FS's
    // mangled name (nir_air.h: air_varying holds one name). A by-name link needs the same string on both sides, so the
    // FS's names are left EMPTY here rather than filled with a name that cannot match (the gap air-vs-fs.md names:
    // the front end would have to record md_str(node, key + 1) for an air.fragment_input). With one varying both
    // sides land on VAR0 by order and the link is by slot (render::link), which is what the milestone needs.
    if (out->stage.kind == kStageVertex) {
        for (unsigned i = 0; i < t.info.num_varyings; i++) {
            const air_varying& var = t.info.varyings[i];
            if (var.slot < VARYING_SLOT_VAR0 || var.slot >= VARYING_SLOT_VAR0 + 32) continue;
            size_t n = var.slot - VARYING_SLOT_VAR0;
            if (out->varyingNames.size() <= n) out->varyingNames.resize(n + 1);
            out->varyingNames[n] = var.name ? var.name : "";
        }
    }
    return out;
}
}  // namespace

std::unique_ptr<CompiledProgram> linkProgram(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, PixelFormat color0,
                                             std::string* why) {
    if (vs == nullptr || fs == nullptr) {
        refuse(why, "linkProgram needs a vertex and a fragment stage; one is missing");
        return nullptr;
    }
    const Stage& V = vs->stage;
    const Stage& F = fs->stage;
    if (V.kind != kStageVertex) {
        refuse(why, vs->name + " is not a vertex stage");
        return nullptr;
    }
    if (F.kind != kStageFragment) {
        refuse(why, fs->name + " is not a fragment stage");
        return nullptr;
    }
    // --- what the first draw does not serve, refused by name before any link (render.hpp names the list) ---
    // (a VS's [[stage_in]] attributes link: what they are in memory is the vertex descriptor's, judged by the draw)
    (void)V;
    for (const CompiledStage* s : {vs.get(), fs.get()}) {
        const Kernel& k = s->stage.k;
        // pushed constant ranges are served (render.cpp: pushedRanges, the compute rule); a device buffer (the 3D IBO table)
        // and an indexed constant buffer (a UBO descriptor) are not yet
        // device buffers link: the draw loads the 3D IBO table and refuses there what it cannot (two stages disagreeing
        // about an index, nothing bound); images in a draw are refused below with the textures' rule
        // sampled textures are served in both stages (render.cpp: the VS_TEX and FS_TEX groups, the FS's prefetch); an
        // image in either is not yet -- render::encode says the same at the draw
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (k.textures[i].kind == kTexImage) {
                refuse(why, stageName(*s) + " stores through texture " + std::to_string(i) + " as an image: images in a draw (the 3D IBO table) are not served");
                return nullptr;
            }
        }
    }
    // [[color(0)]] and up to seven after it, without a gap: the draw's rule (render.cpp), said here at the pipeline's
    // creation; the class of each output past 0 is held to its attachment's format by the draw, which knows the format
    if (F.numColorOutputs > kMaxColorOutputs) {
        refuse(why, stageName(*fs) + " writes " + std::to_string(F.numColorOutputs) + " colour output(s): 8 at most are served (the draw's rule)");
        return nullptr;
    }
    // (a stage writing depth is served: the draw gives its register to the depth test, render.cpp)
    if (F.stencilRefRegid != a6xx::kRegidNone || F.writesStencilref) {
        refuse(why, stageName(*fs) + " writes a stencil reference: no stencil attachment is served");
        return nullptr;
    }
    if (F.sampleMaskRegid != a6xx::kRegidNone || F.writesSmask) {
        refuse(why, stageName(*fs) + " writes a sample mask: no multisampling is served");
        return nullptr;
    }
    // (a stage that runs once a sample is served: one that reads a multisample target, lowerFbRead, and the draw sets
    // PER_SAMP_MODE for it, render.cpp)
    // (a dual-source stage is served: the draw takes its second colour as the blend's second source, render.cpp)
    if (F.readsPrimid) {
        refuse(why, stageName(*fs) + " reads the primitive id: not served");
        return nullptr;
    }
    // --- the colour output's class against the target's format: a float4 into a Unorm/Float format, an integer vector
    // into a Uint one; the hardware converts the FS's raw register as the format says, so a mismatch is garbage, not an
    // error, on the phone
    // Pixel format 0 (Invalid) is a pipeline with no colour attachment 0 -- a depth-only one, or one whose first
    // target is a later index: [[color(0)]], if written, goes nowhere (render.cpp's fsDrawn), so there is no class to match.
    const FormatInfo* format = formatInfo(color0);
    if (format == nullptr && uint32_t(color0) != 0) {
        refuse(why, "pixel format " + std::to_string(uint32_t(color0)) + " is not served");
        return nullptr;
    }
    uint8_t fsClass = kElemFloat;
    for (uint32_t i = 0; i < F.numOutputs; i++) {
        if (F.outputs[i].slot == FRAG_RESULT_DATA0) fsClass = F.outputs[i].pad;
    }
    const uint8_t formatClass = format == nullptr || format->element == kElemFloat ? kElemFloat : kElemUint;
    if (format != nullptr && fsClass != formatClass) {
        refuse(why, stageName(*fs) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + format->name + ", which holds " +
                        className(formatClass));
        return nullptr;
    }
    // --- the pipeline's constant budget: ir3_compiler.c:185 max_const_pipeline = 512 vec4 for gen 6 (ir3_trim_constlen
    // in tu_pipeline.cc:2207 trims when the stages' sum exceeds it; here the sum is refused instead of trimmed)
    constexpr uint32_t kMaxConstPipeline = 512;
    if (V.k.constlen + F.k.constlen > kMaxConstPipeline) {
        refuse(why, "the two stages need " + std::to_string(V.k.constlen + F.k.constlen) + " vec4 of constants together (" + std::to_string(V.k.constlen) +
                        " + " + std::to_string(F.k.constlen) + "): the pipeline has " + std::to_string(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
        return nullptr;
    }
    // --- the link, ours, then held to Mesa's own ir3_link_shaders over the same two tables ---
    auto out = std::make_unique<CompiledProgram>();
    if (!render::link(V, F, &out->program.link, why)) return nullptr;
    {
        // ir3_link_shaders (ir3_shader.h:1311-1361) reads inputs[], inputs_count, outputs[], outputs_count and total_in,
        // which the Stage copied from the real variants verbatim (fillStage; compiler_test holds the copies to the
        // fixture writer's). The variants themselves are not kept past compileStage (CompiledStage has no field for
        // them), so two variants are rebuilt from the Stages for the cross-check, as turnip calls it (tu_pipeline.cc:
        // 889: pack_vs_out true) followed by the position appended at max_loc (:931-942). A disagreement is a bug in
        // src/link.cpp's port and is refused by the field that differs.
        auto fill = [](const Stage& s, ir3_shader_variant& v) {
            v.type = s.kind == kStageVertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
            v.inputs_count = s.numInputs;
            for (uint32_t i = 0; i < s.numInputs; i++) {
                v.inputs[i].slot = s.inputs[i].slot;
                v.inputs[i].regid = s.inputs[i].regid;
                v.inputs[i].compmask = s.inputs[i].compmask;
                v.inputs[i].inloc = s.inputs[i].inloc;
                v.inputs[i].sysval = s.inputs[i].sysval;
                v.inputs[i].bary = s.inputs[i].bary;
                v.inputs[i].flat = s.inputs[i].flat;
                v.inputs[i].half = s.inputs[i].half;
            }
            v.outputs_count = s.numOutputs;
            for (uint32_t i = 0; i < s.numOutputs; i++) {
                v.outputs[i].slot = s.outputs[i].slot;
                v.outputs[i].regid = s.outputs[i].regid;
                v.outputs[i].half = s.outputs[i].half;
            }
            v.total_in = s.totalIn;
        };
        static_assert(sizeof(ir3_shader_variant) < 65536, "two variants fit on the stack");
        ir3_shader_variant mv{}, mf{};
        fill(V, mv);
        fill(F, mf);
        ir3_shader_linkage ml{};
        ir3_link_shaders(&ml, &mv, &mf, true);
        // the varmask as fd6 takes it, before the position (fd6_program.cc:654-658; src/link.cpp says why)
        uint32_t varmask[4] = {ml.varmask[0], ml.varmask[1], ml.varmask[2], ml.varmask[3]};
        uint32_t positionLoc = ml.max_loc;
        ir3_link_add(&ml, VARYING_SLOT_POS, uint8_t(V.positionRegid), 0xf, uint8_t(ml.max_loc));
        // and the point size after it, which turnip adds itself (tu6_emit_vpc, tu_pipeline.cc:944-947), not ir3_link_shaders
        if (V.pointSizeRegid != a6xx::kRegidNone) {
            ir3_link_add(&ml, VARYING_SLOT_PSIZ, uint8_t(V.pointSizeRegid), 0x1, uint8_t(ml.max_loc));
        }
        const Linkage& l = out->program.link;
        std::string differs;
        if (ml.cnt != l.cnt) differs = "cnt " + std::to_string(l.cnt) + " vs Mesa's " + std::to_string(ml.cnt);
        else if (ml.max_loc != l.maxLoc) differs = "maxLoc " + std::to_string(l.maxLoc) + " vs Mesa's " + std::to_string(ml.max_loc);
        else if (positionLoc != l.positionLoc) differs = "positionLoc " + std::to_string(l.positionLoc) + " vs Mesa's " + std::to_string(positionLoc);
        for (uint32_t i = 0; differs.empty() && i < 4; i++) {
            if (varmask[i] != l.varmask[i]) differs = "varmask[" + std::to_string(i) + "]";
        }
        for (uint32_t i = 0; differs.empty() && i < l.cnt; i++) {
            if (ml.var[i].slot != l.var[i].slot || ml.var[i].regid != l.var[i].regid || ml.var[i].compmask != l.var[i].compmask ||
                ml.var[i].loc != l.var[i].loc) {
                differs = "var[" + std::to_string(i) + "]";
            }
        }
        if (!differs.empty()) {
            refuse(why, "render::link disagrees with ir3_link_shaders on " + differs + " for " + vs->name + "+" + fs->name);
            return nullptr;
        }
    }
    out->vs = vs;
    out->fs = fs;
    out->name = vs->name + "+" + fs->name;
    out->program.vs = V;
    out->program.fs = F;
    out->program.fsIboBase = fs->iboBase;
    out->program.ssboWrites = uint8_t((vs->writesMemory ? 1 : 0) | (fs->writesMemory ? 2 : 0));
    out->program.name = out->name.c_str();
    return out;
}

bool functionReflection(const void* bitcode, size_t size, std::string* text, std::string* why) {
    void* mem = ralloc_context(nullptr);
    const char* out = nullptr;
    const char* error = nullptr;
    const int n = air_module_reflection(mem, bitcode, size, &out, &error);
    if (n < 0) {
        ralloc_free(mem);
        return refuse(why, std::string("the front end could not read the function's arguments: ") + (error ? error : "no reason given"));
    }
    *text = out ? out : "";
    ralloc_free(mem);
    return true;
}

bool argumentBufferLayout(const void* bitcode, size_t size, uint32_t set, std::vector<std::pair<uint32_t, uint32_t>>* members, std::string* why) {
    // (Resident Evil 4 asks for encoders on one thread while it compiles on others: with one compiler for the process and
    // no lock around this, the same function's layout came back with 23 members, then 12, its set numbers garbage, and
    // the encoders built from it wrote nothing; each thread has its own compiler now)
    // the interface alone: a body the front end cannot translate yet does not keep a set's layout from being known
    Translation t;
    t.mem = ralloc_context(nullptr);
    air_to_nir_options options{};
    options.interface_only = true;
    const char* error = nullptr;
    t.nir = air_to_nir(t.mem, bitcode, size, nullptr, &options, ir3_get_compiler_options(theCompiler()), &t.info, &error);
    if (t.nir == nullptr) return refuse(why, std::string("the front end refused its interface: ") + (error ? error : "no reason given"));
    members->clear();
    for (unsigned i = 0; i < t.info.num_resources; i++) {
        const air_resource& r = t.info.resources[i];
        if (r.argbuf_set == set && !r.argbuf_whole) members->emplace_back(r.argbuf_id, r.argbuf_offset);
    }
    if (members->empty()) {
        // which sets it has, to tell an index asked wrong from a set the metadata does not describe
        std::string sets;
        for (unsigned i = 0; i < t.info.num_resources; i++) {
            const unsigned at = t.info.resources[i].argbuf_set;
            if (at != ~0u && sets.find("[" + std::to_string(at) + "]") == std::string::npos) sets += "[" + std::to_string(at) + "]";
        }
        return refuse(why, std::string(t.name()) + " has no argument buffer at buffer index " + std::to_string(set) + " (its sets: " +
                               (sets.empty() ? "none" : sets) + "; " + std::to_string(t.info.num_resources) + " resources read)");
    }
    std::sort(members->begin(), members->end());
    return true;
}

#endif

bool bindArgumentBuffers(const std::vector<Resource>& resources, Bindings* b, std::vector<std::shared_ptr<const void>>* kept, std::string* why) {
    bool hasArgbuf = false;
    for (const Resource& r : resources) {
        if (r.argbufSet != ~0u) {
            hasArgbuf = true;
            break;
        }
    }
    if (!hasArgbuf) return true;
    // the sets as the caller bound them: a member's allocated index may be a set's own Metal index (the front end
    // allocates above the direct arguments, and a set is not one), so a member bound there must not change where the
    // next member's set is read from
    const std::vector<Binding> sets = b->buffers;
    for (const Resource& r : resources) {
        if (r.argbufSet == ~0u) continue;
        // a member names nothing until its word does: the slot is emptied first, so that a set bound at the same index
        // is not what a member left unset reads
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer:
            if (r.index < b->buffers.size()) b->buffers[r.index] = Binding{};
            break;
        case Resource::kTexture:
        case Resource::kImage:
            if (r.index < b->textures.size()) b->textures[r.index] = nullptr;
            break;
        case Resource::kSampler:
            if (r.index < b->samplers.size()) b->samplers[r.index] = nullptr;
            break;
        default:
            break;
        }
        if (r.argbufSet >= sets.size() || sets[r.argbufSet].buffer == nullptr) {
            *why = "argument buffer " + std::to_string(r.argbufSet) + " (" + r.typeName + "'s set) is not bound";
            return false;
        }
        const Binding& set = sets[r.argbufSet];
        // the set itself, for the numbers in it: bound where the set is, the shader reading its members' offsets
        if (r.argbufOffset == kArgbufWhole) {
            if (b->buffers.size() <= r.index) b->buffers.resize(r.index + 1);
            b->buffers[r.index] = set;
            continue;
        }
        // (the subtract form, so neither set.offset -- the app's setBuffer:offset: -- nor the member's own offset can wrap
        // the sum past the buffer and pass; the bytes bound from set.offset on, 0 when set.offset is itself past the end)
        const uint64_t bound = set.offset <= set.buffer->length() ? set.buffer->length() - set.offset : 0;
        if (set.buffer->contents() == nullptr || set.offset > set.buffer->length() || r.argbufOffset > bound || 8 > bound - r.argbufOffset) {
            *why = "argument buffer " + std::to_string(r.argbufSet) + ": its member at byte " + std::to_string(r.argbufOffset) + " lies past the " +
                   std::to_string(bound) + " bytes bound";
            return false;
        }
        uint64_t word = 0;
        memcpy(&word, static_cast<const uint8_t*>(set.buffer->contents()) + set.offset + r.argbufOffset, 8);
        if (word == 0) continue;
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer: {
            uint64_t offset = 0;
            std::shared_ptr<Buffer> buffer = bufferAt(word, &offset);
            if (buffer == nullptr) continue;
            if (b->buffers.size() <= r.index) b->buffers.resize(r.index + 1);
            b->buffers[r.index] = Binding{buffer.get(), offset};
            kept->push_back(buffer);
            break;
        }
        case Resource::kTexture:
        case Resource::kImage: {
            std::shared_ptr<Texture> t = Texture::byResourceId(word);
            if (t == nullptr) continue;
            if (b->textures.size() <= r.index) b->textures.resize(r.index + 1, nullptr);
            b->textures[r.index] = t.get();
            kept->push_back(t);
            break;
        }
        case Resource::kSampler: {
            const Sampler* s = samplerById(word);
            if (s == nullptr) continue;
            if (b->samplers.size() <= r.index) b->samplers.resize(r.index + 1, nullptr);
            b->samplers[r.index] = s;
            break;
        }
        default:
            break;
        }
    }
    return true;
}

bool preferWithoutPreamble(const Kernel& with, const Kernel& without) {
    return without.pvtmemSize < with.pvtmemSize || (without.pvtmemSize == with.pvtmemSize && without.maxReg < with.maxReg);
}

}  // namespace arcturus::engine

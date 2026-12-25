// Adreno's compiler behind the engine's: Mesa's ir3, from the NIR the front end made to the words a Kernel carries, and
// the tables of registers a draw is programmed from.
//
// SPDX-License-Identifier: MIT
//
// All of what is ir3's is here and in the files that write PM4 (render.cpp, compute.cpp, pm4.cpp); compiler.cpp knows
// only Backend (compile.hpp). A build with no freedreno in its Mesa (ARCTURUS_ENGINE_NO_ADRENO) has this file say so.
#include "compiler/compile.hpp"

#ifdef ARCTURUS_ENGINE_MESA
#ifdef ARCTURUS_ENGINE_ADRENO

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

#include "adreno/a6xx.hpp"
#include "common/freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"

namespace arcturus::engine {

namespace {

// A compiler for the chip, as the kernel names it (Mesa's table resolves 0x06030500 to the Adreno 7c+ Gen 3 row), one for
// each thread that compiles: ir3 keeps state in the compiler object (compileStage turns its preamble off and on again),
// and with one for the process and a lock around every compilation the window server's thread waited for whatever the
// specialising thread had begun -- 1 to 2.5 s an uber shader variant on the phone, 140 of them behind Settings, and a
// buffer took up to 5 s from made to committed. The front end keeps nothing between calls. What
// one thread compiles is what the same compilation alone makes: sweep -j compares them word for word.
struct ThreadCompiler {
    ir3_compiler* compiler = nullptr;
    uint32_t chip;
    explicit ThreadCompiler(uint32_t chip_) : chip(chip_) {
        fd_dev_id id{};
        id.gpu_id = 0;
        id.chip_id = chip;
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
    // (made at a thread's first compilation, gone with the thread or when the process opens a device of another chip)
    thread_local std::unique_ptr<ThreadCompiler> mine;
    const uint32_t chip = target().chip;
    if (mine == nullptr || mine->chip != chip) {
        mine.reset();
        mine = std::make_unique<ThreadCompiler>(chip);
    }
    return mine->compiler;
}

// what ir3 made of a Translation's NIR
struct Made {
    ir3_shader* shader = nullptr;         // the hand-built shader; its variant hangs off it
    ir3_shader_variant* v = nullptr;
    uint32_t* bin = nullptr;              // the assembled binary (ralloc'd under the variant)
    Made() = default;
    Made(const Made&) = delete;
    Made& operator=(const Made&) = delete;
    ~Made() {
        if (shader != nullptr) ralloc_free(shader);
    }
};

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
    nir_variable* var = nir_local_variable_create(entry, glsl_array_type(glsl_uint_type(), words, 0), "darwin_scratch");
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

// Which order the lowering runs in, because the two consumers Mesa has for this NIR disagree and the fixtures follow
// one each (compiler/mesa/ir3-dump.patch runs the same two orders, so a fixture and an in-process compile agree):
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
// compiler/mesa/ir3-dump.patch runs the same, so that a fixture and a compile here agree.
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
// 32 bits on both sides. The fixture writer (compiler/mesa/ir3-dump.patch: widen_half_varyings) runs the same pass.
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

// A 16-bit screen-space derivative is taken at 32 bits. ir3 emits dsx and dsy at the source's own size, and on the
// phone dsx.f16 returned the y derivative: probe 9u2's fwidth of y / 64, whose x derivative is 0, came out 1/32 in half
// and 1/64 in float. CoreAnimation's rounded-rect coverage is fwidth of a half texcoord, and with the wrong one its
// edges were noise. The value is widened, its derivative taken, and narrowed again; the same pass is in the fixture
// writer (compiler/mesa/ir3-dump.patch: lower_half_derivatives), so the fixtures are what compileStage makes.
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

// Which of the slots lowerFbRead made are read for their own attachment alone: FB_OWN set where all that comes of the
// slot's fetches is the colour written to the attachment they read. CoreAnimation draws its layers into two screens at
// once, the second in RGBA16Float, blending each in the shader with what that screen held; a pass that does not keep the
// second screen then has no use for the fetch either. Followed forward through the values; anything that is not a value
// (a branch, a discard, a depth, memory, an address, a variable) counts as reaching everything.
bool reachesOnly(nir_def* from, unsigned target) {
    std::vector<nir_def*> next{from};
    std::set<nir_def*> seen{from};
    while (!next.empty()) {
        nir_def* def = next.back();
        next.pop_back();
        nir_foreach_use_including_if(src, def) {
            if (nir_src_is_if(src)) return false;
            nir_instr* user = nir_src_parent_instr(src);
            if (user->type == nir_instr_type_intrinsic) {
                nir_intrinsic_instr* in = nir_instr_as_intrinsic(user);
                // (the outputs are still variables here, each stored to whole: no index, no second source)
                if (in->intrinsic != nir_intrinsic_store_deref || src != &in->src[1]) return false;
                const nir_deref_instr* to = nir_src_as_deref(in->src[0]);
                if (to == nullptr || to->deref_type != nir_deref_type_var || to->var->data.mode != nir_var_shader_out ||
                    to->var->data.location != int(FRAG_RESULT_DATA0 + target) || to->var->data.index != 0) return false;
                continue;
            }
            nir_def* made = user->type == nir_instr_type_alu   ? &nir_instr_as_alu(user)->def
                            : user->type == nir_instr_type_phi ? &nir_instr_as_phi(user)->def
                                                               : nullptr;
            if (made == nullptr) return false;
            if (seen.insert(made).second) next.push_back(made);
        }
    }
    return true;
}

void findOwnFetches(nir_shader* nir, const uint8_t fbTargets[kMaxTextureSlots], bool fbOwn[kMaxTextureSlots]) {
    if (nir->info.stage != MESA_SHADER_FRAGMENT) return;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) fbOwn[i] = fbTargets[i] != 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_deref &&
                    nir_deref_mode_may_be(nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]), nir_var_shader_out)) {
                    // (an output read back: what was stored in it goes on from there)
                    for (uint32_t i = 0; i < kMaxTextureSlots; i++) fbOwn[i] = false;
                    return;
                }
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr* tx = nir_instr_as_tex(instr);
                if (tx->texture_index >= kMaxTextureSlots || fbTargets[tx->texture_index] == 0) continue;
                if (!reachesOnly(&tx->def, fbTargets[tx->texture_index] - 1u)) fbOwn[tx->texture_index] = false;
            }
        }
    }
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

bool compileVariant(Translation& t, Made& m, PassOrder order, std::string* why) {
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
    findOwnFetches(nir, t.fbTargets, t.fbOwn);

    m.shader = static_cast<ir3_shader*>(rzalloc_size(nullptr, sizeof(ir3_shader)));
    m.shader->compiler = compiler;
    m.shader->type = nir->info.stage;
    m.shader->nir = nir;
    ir3_nir_post_finalize(m.shader);
    phase("ir3_nir_post_finalize");
    // (and what the widening left -- f2f16 of an f2f32 -- folded as ir3's own passes leave nothing to fold: its variant
    // lowering asserts that the loop has no more to do)
    if (nir_shader_intrinsics_pass(nir, widenHalfVarying, nir_metadata_control_flow, nullptr)) {
        ir3_optimize_loop(compiler, &m.shader->options.nir_options, nir);
    }
    ir3_shader_variant* v = static_cast<ir3_shader_variant*>(rzalloc_size(m.shader, sizeof(ir3_shader_variant)));
    m.v = v;
    v->type = m.shader->type;   // the key stays zero: no ucp, msaa, sample shading or rasterflat (ir3_cmdline.c:336, 504)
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
    m.shader->variants = v;
    m.shader->variant_count = 1;
    if (nir->info.stage == MESA_SHADER_FRAGMENT && needsQuadHelpers(nir)) nir->info.fs.needs_quad_helper_invocations = true;
    if (ir3_compile_shader_nir(compiler, m.shader, v) != 0) return refuse(why, std::string("ir3 refused ") + t.name());
    phase("ir3_compile_shader_nir");
    {
        std::string name = t.name();
        if (!fixPrefetchSamplers(nir, v, &name, why)) return false;
    }
    m.bin = static_cast<uint32_t*>(ir3_shader_assemble(v));
    if (m.bin == nullptr) return refuse(why, std::string("ir3 compiled ") + t.name() + " and could not assemble it");
    return true;
}

// The Kernel, field for field as compiler/mesa/ir3-dump.patch writes a fixture (its emit_kernel_fields), the owned
// vectors it points into, the resources as the front end declared them with the instructions' shape beside each, and
// the listing. HIGHEST_SAMPLER is walkTextures' (see numSamp below). The compute-only fields of a vertex or fragment
// stage come out at their zeros / kNoRegid / kNoConstRegid from the same lines, as render.hpp says a Stage's do.
bool fillVariant(Translation& t, const Made& m, const KernelHome& out, uint32_t highestSampler, std::string* why) {
    ir3_shader_variant* v = m.v;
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
    if (!declareResources(t, out, why)) return false;
    out.words.assign(m.bin, m.bin + v->info.size / 4);
    out.immediates.assign(cs->immediates, cs->immediates + cs->immediates_count);
    if (listingsWanted()) {
        char* text = nullptr;
        size_t length = 0;
        FILE* f = open_memstream(&text, &length);
        if (f != nullptr) {
            ir3_shader_disasm(v, m.bin, f);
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
    markUndeclared(t, k);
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

// The fields of render.hpp's Stage after its Kernel, from the variant the way turnip and fd6 read them (the field
// comments in render.hpp name the register each feeds), with the semantics of compiler/mesa/ir3-dump.patch's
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

bool fillTables(Translation& t, const Made& m, const OutputClasses& oc, Stage& s, std::string* why) {
    const ir3_shader_variant* v = m.v;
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
    s.earlyTests = v->type == MESA_SHADER_FRAGMENT && v->fs.early_fragment_tests;
    return true;
}

// ours held to Mesa's own link over the same two tables
bool sameLink(const Stage& V, const Stage& F, const Linkage& l, std::string* why) {
    // ir3_link_shaders (ir3_shader.h:1311-1361) reads inputs[], inputs_count, outputs[], outputs_count and total_in,
    // which the Stage copied from the real variants verbatim (fillStage; compiler_test holds the copies to the
    // fixture writer's). The variants themselves are not kept past compileStage (CompiledStage has no field for
    // them), so two variants are rebuilt from the Stages for the cross-check, as turnip calls it (tu_pipeline.cc:
    // 889: pack_vs_out true) followed by the position appended at max_loc (:931-942). A disagreement is a bug in
    // compiler/link.cpp's port and is refused by the field that differs.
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
    // the varmask as fd6 takes it, before the position (fd6_program.cc:654-658; compiler/link.cpp says why)
    uint32_t varmask[4] = {ml.varmask[0], ml.varmask[1], ml.varmask[2], ml.varmask[3]};
    uint32_t positionLoc = ml.max_loc;
    ir3_link_add(&ml, VARYING_SLOT_POS, uint8_t(V.positionRegid), 0xf, uint8_t(ml.max_loc));
    // and the point size after it, which turnip adds itself (tu6_emit_vpc, tu_pipeline.cc:944-947), not ir3_link_shaders
    if (V.pointSizeRegid != a6xx::kRegidNone) {
        ir3_link_add(&ml, VARYING_SLOT_PSIZ, uint8_t(V.pointSizeRegid), 0x1, uint8_t(ml.max_loc));
    }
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
    if (!differs.empty()) *why = "render::link disagrees with ir3_link_shaders on " + differs;
    return differs.empty();
}

class Adreno final : public Backend {
    const nir_shader_compiler_options* options(std::string* why) override {
        ir3_compiler* c = theCompiler();
        if (c == nullptr) {
            char chip[16];
            snprintf(chip, sizeof chip, "0x%08x", target().chip);
            refuse(why, std::string("ir3 has no compiler for chip ") + chip);
            return nullptr;
        }
        return ir3_get_compiler_options(c);
    }
    bool compile(Translation& t, bool graphics, std::string* why) override {
        auto m = std::make_shared<Made>();
        t.made = m;
        return compileVariant(t, *m, graphics ? PassOrder::kGraphics : PassOrder::kCompute, why);
    }
    bool fillKernel(Translation& t, const KernelHome& out, uint32_t highestSampler, std::string* why) override {
        return fillVariant(t, *static_cast<Made*>(t.made.get()), out, highestSampler, why);
    }
    bool fillStage(Translation& t, const OutputClasses& classes, Stage& s, std::string* why) override {
        return fillTables(t, *static_cast<Made*>(t.made.get()), classes, s, why);
    }
    bool oneBufferTable() const override { return true; }
    // without the preamble, whose registers count against every fiber of a stage (compileStage)
    bool thrifty(bool on) override {
        ir3_compiler* c = theCompiler();
        if (on && !c->has_preamble) return false;
        c->has_preamble = !on;
        return true;
    }
    bool linked(const Stage& v, const Stage& f, const Linkage& l, std::string* differs) override { return sameLink(v, f, l, differs); }
};

}  // namespace

Backend* adrenoBackend() {
    static Adreno* a = new Adreno;
    return a;
}

}  // namespace arcturus::engine

#else

namespace arcturus::engine {

namespace {
class NoAdreno final : public Backend {
    const nir_shader_compiler_options* options(std::string* why) override {
        refuse(why, "no compiler for an Adreno in this build: its Mesa was built without freedreno");
        return nullptr;
    }
    bool compile(Translation&, bool, std::string* why) override { return options(why) != nullptr; }
    bool fillKernel(Translation&, const KernelHome&, uint32_t, std::string* why) override { return options(why) != nullptr; }
    bool fillStage(Translation&, const OutputClasses&, Stage&, std::string* why) override { return options(why) != nullptr; }
    bool oneBufferTable() const override { return true; }
    bool thrifty(bool) override { return false; }
    bool linked(const Stage&, const Stage&, const Linkage&, std::string*) override { return true; }
};
}  // namespace

Backend* adrenoBackend() {
    static NoAdreno* a = new NoAdreno;
    return a;
}

}  // namespace arcturus::engine

#endif
#endif

// The other way from vulkan/shader.cpp: SPIR-V to NIR, by the code Mesa's own Vulkan drivers read it with, and its
// descriptors back to the numbers this engine's compilers know. nir_validate looks at every step (a debug build of Mesa).
//
// SPDX-License-Identifier: MIT
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include "tests/spirv/read_back.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include "compiler/compile.hpp"
#include "nir_builder.h"
#include "nir_deref.h"
#include "spirv/nir_spirv.h"
#include "spirv/spirv_info.h"
#include "vulkan/shader.hpp"

namespace arcturus::engine::vulkan {

namespace {

std::atomic<unsigned> gRead{0}, gRefused{0};

// a size the pipeline would give, put where a kernel's is not known until it is dispatched
constexpr uint32_t kSizeUnknown = 0x5a5a0000;

bool descriptors(nir_builder* b, nir_instr* instr, void*) {
    b->cursor = nir_before_instr(instr);
    if (instr->type == nir_instr_type_load_const) {
        nir_load_const_instr* c = nir_instr_as_load_const(instr);
        const uint32_t v = c->def.bit_size == 32 && c->def.num_components == 1 ? c->value[0].u32 : 0;
        if (v < kSizeUnknown || v > kSizeUnknown + 2) return false;
        nir_def_replace(&c->def, nir_channel(b, nir_load_workgroup_size(b), v - kSizeUnknown));
        return true;
    }
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
    switch (in->intrinsic) {
    case nir_intrinsic_vulkan_resource_index: {
        // (a block is what a descriptor of set 0 is: its binding, and an offset into it)
        nir_def_replace(&in->def, nir_imm_ivec2(b, int(nir_intrinsic_binding(in)), 0));
        return true;
    }
    case nir_intrinsic_load_vulkan_descriptor: nir_def_replace(&in->def, in->src[0].ssa); return true;
    default: return false;
    }
}

bool blockOf(nir_src* s, uint32_t* n) {
    if (!nir_src_is_const(*s)) return false;
    *n = uint32_t(nir_src_as_uint(*s));
    return true;
}
// device buffers from kDeviceBuffers on, and below it constant ones too large to be uniform buffers
bool buffers(nir_builder* b, nir_instr* instr, void*) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
    uint32_t at, n;
    switch (in->intrinsic) {
    case nir_intrinsic_load_ssbo: case nir_intrinsic_get_ssbo_size: case nir_intrinsic_ssbo_atomic: case nir_intrinsic_ssbo_atomic_swap: at = 0; break;
    case nir_intrinsic_store_ssbo: at = 1; break;
    default: return false;
    }
    if (!blockOf(&in->src[at], &n)) return false;
    b->cursor = nir_before_instr(instr);
    if (n >= kDeviceBuffers) {
        nir_src_rewrite(&in->src[at], nir_imm_int(b, int(n - kDeviceBuffers)));
        return true;
    }
    if (in->intrinsic != nir_intrinsic_load_ssbo) return false;
    nir_def* v = nir_load_ubo(b, in->def.num_components, in->def.bit_size, nir_imm_int(b, int(n)), in->src[1].ssa, .align_mul = 4, .align_offset = 0,
                              .range_base = 0, .range = ~0u);
    nir_def_replace(&in->def, v);
    return true;
}

uint32_t bindingOf(nir_src* deref) { return nir_deref_instr_get_variable(nir_src_as_deref(*deref))->data.binding; }
bool textures(nir_builder* b, nir_instr* instr, void*) {
    b->cursor = nir_before_instr(instr);
    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr* t = nir_instr_as_tex(instr);
        for (nir_tex_src_type type : {nir_tex_src_texture_deref, nir_tex_src_sampler_deref}) {
            const int i = nir_tex_instr_src_index(t, type);
            if (i < 0) continue;
            const uint32_t binding = bindingOf(&t->src[i].src);
            if (type == nir_tex_src_texture_deref) t->texture_index = binding;
            else t->sampler_index = binding - kSamplers;
            nir_tex_instr_remove_src(t, unsigned(i));
        }
        return true;
    }
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
    switch (in->intrinsic) {
    case nir_intrinsic_image_deref_load: case nir_intrinsic_image_deref_store: case nir_intrinsic_image_deref_size: {
        const uint32_t binding = bindingOf(&in->src[0]);
        if (binding >= kInputAttachments) {
            // an attachment read back is the framebuffer fetch it was made of
            nir_io_semantics io{};
            io.location = FRAG_RESULT_DATA0 + (binding - kInputAttachments);
            io.num_slots = 1;
            nir_def* v = nir_load_output(b, in->def.num_components, in->def.bit_size, nir_imm_int(b, 0), .base = 0, .range = 1, .component = 0,
                                         .dest_type = nir_intrinsic_dest_type(in), .io_semantics = io);
            nir_def_replace(&in->def, v);
            return true;
        }
        nir_rewrite_image_intrinsic(in, nir_imm_int(b, int(binding - kStorageImages)), false);
        return true;
    }
    default: return false;
    }
}

nir_shader* fromSpirv(const std::vector<uint32_t>& spirv, gl_shader_stage stage, bool sizeKnown, const nir_shader_compiler_options* options) {
    static const spirv_capabilities all = [] {
        spirv_capabilities c;
        memset(&c, 1, sizeof c);   // (a bool each)
        return c;
    }();
    spirv_to_nir_options o{};
    o.environment = NIR_SPIRV_VULKAN;
    o.capabilities = &all;
    o.ubo_addr_format = o.ssbo_addr_format = nir_address_format_32bit_index_offset;
    o.shared_addr_format = nir_address_format_32bit_offset;
    o.skip_os_break_in_debug_build = true;
    o.debug.func = [](void*, nir_spirv_debug_level level, size_t at, const char* what) {
        if (level >= NIR_SPIRV_DEBUG_LEVEL_WARNING) std::fprintf(stderr, "SPIR-V word %zu: %s\n", at / 4, what);
    };
    nir_spirv_specialization sizes[3] = {};
    for (uint32_t i = 0; i < 3; i++) sizes[i].id = i, sizes[i].value.u32 = kSizeUnknown + i;
    nir_shader* nir = spirv_to_nir(spirv.data(), spirv.size(), sizes, sizeKnown ? 0 : 3, stage, "main", &o, options);
    if (nir == nullptr) return nullptr;
    nir_validate_shader(nir, "after spirv_to_nir");
    if (!sizeKnown) nir->info.workgroup_size_variable = true;
    NIR_PASS(_, nir, nir_shader_instructions_pass, descriptors, nir_metadata_control_flow, nullptr);
    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_all);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_inline_functions);
    NIR_PASS(_, nir, nir_copy_prop);
    NIR_PASS(_, nir, nir_opt_deref);
    nir_remove_non_entrypoints(nir);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_variable_mode(nir_var_mem_ubo | nir_var_mem_ssbo), nir_address_format_32bit_index_offset);
    NIR_PASS(_, nir, nir_copy_prop);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_shader_instructions_pass, buffers, nir_metadata_control_flow, nullptr);
    NIR_PASS(_, nir, nir_shader_instructions_pass, textures, nir_metadata_control_flow, nullptr);
    NIR_PASS(_, nir, nir_opt_dce);
    NIR_PASS(_, nir, nir_remove_dead_variables, nir_variable_mode(nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo), nullptr);
    return nir;
}

nir_shader* again(gl_shader_stage stage, const Kernel& k, const nir_shader_compiler_options* options, std::string* why) {
    const bool compute = stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT;
    ShaderOptions o = optionsOf(k, compute ? kKernel : stage == MESA_SHADER_VERTEX ? kVertex : kFragment);
    o.has = kHasDemote | kHasStencilExport | kHasLayerFromVertex;
    // (the other way to discard, on every other stage)
    if (gRead & 1) o.has &= ~uint32_t(kHasDemote);
    std::vector<uint32_t> spirv;
    ShaderUses uses{};
    gRead++;
    if (!toSpirv(k, o, &spirv, &uses, why)) {
        gRefused++;
        return nullptr;
    }
    if (const char* dir = std::getenv("ARCTURUS_ENGINE_SPIRV_DIR")) {
        static std::atomic<unsigned> n{0};
        const std::string path = std::string(dir) + "/" + std::to_string(n++) + "-" + (k.name ? k.name : "stage") + ".spv";
        if (FILE* f = std::fopen(path.c_str(), "wb")) std::fwrite(spirv.data(), 4, spirv.size(), f), std::fclose(f);
    }
    nir_shader* nir = fromSpirv(spirv, compute ? MESA_SHADER_COMPUTE : stage, !(compute && k.localSizeVariable), options);
    if (nir == nullptr) *why = std::string(k.name ? k.name : "a stage") + ": Mesa does not read the SPIR-V made of it";
    return nir;
}

}  // namespace

void readBack(bool on) { cpu::secondWay() = on ? again : nullptr; }
ReadBack readSoFar() { return {gRead, gRefused}; }

}  // namespace arcturus::engine::vulkan
#endif

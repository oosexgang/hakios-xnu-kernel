// The processor's shader compiler: NIR to the instructions of cpu.hpp.
//
// SPDX-License-Identifier: MIT
//
// Nothing of ir3 or freedreno is used, only Mesa's own NIR passes. The way through:
//
//   lower      system values, inputs and outputs, local arrays, 64-bit integers, vectors to scalars
//   leave SSA  a value that meets at a branch's end becomes a register, written for the lanes that came that way
//   select     each NIR instruction as one or two of ours. What is the same for a whole draw goes to a part of its own
//              that is run once (constants, uniforms, what is worked out of them alone)
//   slots      a linear scan over the program gives each value its place
//
// A 16-bit float is kept as a 32-bit one wherever only arithmetic looks at it: the rounding to half is what a GPU saves
// registers with, and the processor would pay for it twice, so only a value whose bits are looked at is rounded.
#include "compiler/compile.hpp"

#ifdef ARCTURUS_ENGINE_MESA

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "adreno/a6xx.hpp"
#include "cpu/cpu.hpp"
#include "nir_builder.h"

namespace arcturus::engine::cpu {

namespace {

// what a compiled stage says of itself beside its instructions (cpu/compile.cpp): what a Stage is filled from
struct Facts {
    uint32_t attributes = 0;                  // a vertex stage's, a bit each
    uint8_t varyings[kMaxVaryings] = {};      // the components written (a vertex stage) or read (a fragment stage) of each
    uint32_t flat = 0;                        // of those read, the ones not interpolated
    bool position = false, pointSize = false, layer = false, viewport = false;
    uint8_t clip = 0;                         // the clip distances written
    uint8_t colors[kMaxColorOutputs] = {};    // the components written of each
    bool dualSource = false, depth = false, stencil = false, sampleMask = false;
    bool primitiveId = false, vertexId = false, instanceId = false, fragCoord = false, frontFace = false;
    uint32_t sharedBytes = 0, localSize[3] = {1, 1, 1};
    bool localSizeVariable = false;
};

const nir_shader_compiler_options* nirOptions() {
    static const nir_shader_compiler_options options = [] {
        nir_shader_compiler_options o{};
        o.lower_fpow = true;
        o.lower_scmp = true;
        o.lower_flrp16 = o.lower_flrp32 = o.lower_flrp64 = true;
        o.lower_fmod = true;
        o.lower_isign = true;
        o.lower_ldexp = true;
        o.lower_uadd_carry = o.lower_usub_borrow = true;
        o.lower_mul_2x32_64 = true;
        o.fuse_ffma16 = o.fuse_ffma32 = true;
        o.lower_extract_byte = o.lower_extract_word = o.lower_insert_byte = o.lower_insert_word = true;
        o.lower_bitfield_insert = o.lower_bitfield_extract = true;
        o.lower_pack_half_2x16 = o.lower_pack_snorm_4x8 = o.lower_pack_snorm_2x16 = o.lower_pack_unorm_4x8 = o.lower_pack_unorm_2x16 = true;
        o.lower_unpack_half_2x16 = o.lower_unpack_snorm_4x8 = o.lower_unpack_snorm_2x16 = o.lower_unpack_unorm_4x8 = o.lower_unpack_unorm_2x16 = true;
        o.lower_fdph = true;
        o.lower_hadd = o.lower_hadd64 = true;
        o.lower_uadd_sat = o.lower_usub_sat = o.lower_iadd_sat = true;
        o.lower_fisnormal = true;
        o.lower_to_scalar = true;
        o.has_fsub = o.has_isub = true;
        o.support_16bit_alu = true;
        o.max_unroll_iterations = 16;
        o.lower_int64_options = nir_lower_int64_options(~0);
        o.lower_doubles_options = nir_lower_doubles_options(~0);
        return o;
    }();
    return &options;
}

int vec4Size(const struct glsl_type* type, bool) { return int(glsl_count_vec4_slots(type, false, false)); }

// an integer operation on 8 or 16 bits is worked out in 32 (a value is kept zero-extended: what does not care for the sign is left)
unsigned intBits(const nir_instr* instr, void*) {
    if (instr->type != nir_instr_type_alu) return 0;
    const nir_alu_instr* a = nir_instr_as_alu(instr);
    const unsigned bits = std::min(a->def.bit_size == 1 ? 64u : unsigned(a->def.bit_size), unsigned(a->src[0].src.ssa->bit_size));
    if (bits != 8 && bits != 16) return 0;
    switch (a->op) {
    case nir_op_iadd: case nir_op_isub: case nir_op_imul: case nir_op_ineg: case nir_op_iabs: case nir_op_idiv: case nir_op_irem: case nir_op_imod:
    case nir_op_udiv: case nir_op_umod: case nir_op_imin: case nir_op_imax: case nir_op_umin: case nir_op_umax: case nir_op_ishl: case nir_op_ishr:
    case nir_op_ushr: case nir_op_inot: case nir_op_ilt: case nir_op_ige: case nir_op_imul_high: case nir_op_umul_high: case nir_op_iadd_sat:
    case nir_op_isub_sat: case nir_op_uadd_sat: case nir_op_isign:
        return 32;
    default: return 0;
    }
}

// the arrays a function indexes at run time, as private memory: natural sizes
void scratchLayout(const struct glsl_type* type, unsigned* size, unsigned* align) { glsl_get_natural_size_align_bytes(type, size, align); }
void sharedLayout(const struct glsl_type* type, unsigned* size, unsigned* align) {
    const unsigned c = glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8, n = glsl_get_vector_elements(type);
    *size = c * n;
    *align = c * (n == 3 ? 4 : n);
}

bool everyBlockReached(nir_function_impl* impl) {
    nir_metadata_require(impl, nir_metadata_dominance);
    nir_foreach_block(block, impl) {
        if (block != nir_start_block(impl) && block->imm_dom == nullptr) return false;
    }
    return true;
}

// Constants out of the loops they were first used in: used after one as well they would leave it through a phi, and what
// has to be a constant (a buffer's number) would be a value.
void constantsFirst(nir_shader* nir) {
    nir_function_impl* impl = nir_shader_get_entrypoint(nir);
    nir_foreach_block(block, impl) {
        nir_foreach_instr_safe(instr, block) {
            if (instr->type == nir_instr_type_load_const) nir_instr_move(nir_before_impl(impl), instr);
        }
    }
    nir_metadata_preserve(impl, nir_metadata_control_flow);
}

void optimize(nir_shader* nir) {
    bool progress;
    uint32_t turns = 0;
    do {
        progress = false;
        NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
        NIR_PASS(progress, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
        NIR_PASS(progress, nir, nir_lower_phis_to_scalar, true);
        NIR_PASS(progress, nir, nir_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_cse);
        NIR_PASS(progress, nir, nir_opt_dead_cf);
        // (a short branch both ways of which are plain arithmetic is worked out both ways: a mask costs more)
        NIR_PASS(progress, nir, nir_opt_peephole_select, 12, true, true);
        NIR_PASS(progress, nir, nir_opt_algebraic);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_undef);
        bool loops = false;
        NIR_PASS(loops, nir, nir_opt_loop);
        if (loops) {
            progress = true;
            NIR_PASS(progress, nir, nir_copy_prop);
            NIR_PASS(progress, nir, nir_opt_dce);
        }
        NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_options(0));
        NIR_PASS(progress, nir, nir_opt_remove_phis);
        NIR_PASS(progress, nir, nir_opt_loop_unroll);
    } while (progress && ++turns < 60);
}

// a system value that is the same for every lane of a draw or a dispatch
bool drawConstant(nir_intrinsic_op op) {
    switch (op) {
    case nir_intrinsic_load_base_vertex: case nir_intrinsic_load_first_vertex: case nir_intrinsic_load_base_instance: case nir_intrinsic_load_draw_id:
    case nir_intrinsic_load_num_workgroups: case nir_intrinsic_load_workgroup_size: case nir_intrinsic_load_num_subgroups:
        return true;
    default: return false;
    }
}

// --- selection ------------------------------------------------------------------------------------------------------------

struct Value {
    uint32_t bits = kNoSlot;    // as the bits it has (a half: its 16)
    uint32_t high = kNoSlot;    // a 64-bit value's upper half
    uint32_t flt = kNoSlot;     // as a 32-bit float (a 32-bit value: the same as BITS)
};
enum : uint8_t { kNeedBits = 1, kNeedFloat = 2 };

struct Selector {
    nir_shader* nir;
    nir_function_impl* impl;
    Facts* facts;
    std::string* why;
    uint32_t samples;
    uint32_t flags = 0;
    bool ok = true;

    std::vector<uint32_t> before, main;      // the part once a draw, and the rest, over values not yet given slots
    std::vector<uint32_t>* at = &main;
    uint32_t values = 0, instructions = 0;
    std::vector<uint32_t> first;             // a definition's first component in VALUE
    std::vector<Value> value;
    std::vector<uint8_t> needs;              // of VALUE: how it is looked at
    std::vector<uint8_t> uniform;            // a definition the same for every lane
    std::vector<uint8_t> floatRegister;      // a 16-bit register every reader of which takes a float
    std::unordered_map<uint32_t, uint32_t> constants;
    std::vector<std::pair<uint32_t, uint32_t>> ends;   // where a skipped side of a branch goes on: fixed at the enclosing end

    bool no(const std::string& what) {
        if (ok) *why = std::string(nir->info.name ? nir->info.name : "the function") + ": " + what + " is not served on the processor";
        ok = false;
        return false;
    }

    uint32_t fresh() { return values++; }
    uint32_t emit(Op op, std::initializer_list<uint32_t> operands) {
        const uint32_t where = uint32_t(at->size());
        at->push_back(uint32_t(op) | uint32_t(operands.size() + 1) << 16);
        at->insert(at->end(), operands);
        instructions++;
        return where;
    }
    uint32_t unary(Op op, uint32_t a) {
        const uint32_t d = fresh();
        emit(op, {d, a});
        return d;
    }
    uint32_t binary(Op op, uint32_t a, uint32_t b) {
        const uint32_t d = fresh();
        emit(op, {d, a, b});
        return d;
    }
    uint32_t withNumber(Op op, uint32_t a, uint32_t n) { return binary(op, a, n); }
    uint32_t constant(uint32_t v) {
        auto it = constants.find(v);
        if (it != constants.end()) return it->second;
        std::vector<uint32_t>* was = at;
        at = &before;
        const uint32_t d = fresh();
        emit(kConst, {d, v});
        at = was;
        return constants[v] = d;
    }

    uint32_t indexOf(const nir_def* d, uint32_t c) const { return first[d->index] + c; }
    Value& of(const nir_def* d, uint32_t c) { return value[indexOf(d, c)]; }

    static bool constantOf(const nir_def* d, uint32_t c, uint64_t* v) {
        if (d->parent_instr->type != nir_instr_type_load_const) return false;
        *v = nir_const_value_as_uint(nir_instr_as_load_const(d->parent_instr)->value[c], d->bit_size);
        return true;
    }
    static float halfValue(uint32_t h) { return _mesa_half_to_float(uint16_t(h)); }
    static uint32_t bitsOf(float f) {
        uint32_t u;
        memcpy(&u, &f, 4);
        return u;
    }

    // a component's value for an instruction: as bits, as a float, as a 64-bit value's upper half
    uint32_t bits(const nir_def* d, uint32_t c) {
        uint64_t v;
        if (constantOf(d, c, &v)) return constant(d->bit_size == 1 ? (v ? ~0u : 0u) : uint32_t(v));
        Value& x = of(d, c);
        if (x.bits == kNoSlot && x.flt != kNoSlot) return unary(kF2h, x.flt);   // (an unforeseen look at the bits)
        return x.bits == kNoSlot ? constant(0) : x.bits;
    }
    uint32_t high(const nir_def* d, uint32_t c) {
        uint64_t v;
        if (constantOf(d, c, &v)) return constant(uint32_t(v >> 32));
        Value& x = of(d, c);
        return x.high == kNoSlot ? constant(0) : x.high;
    }
    uint32_t flt(const nir_def* d, uint32_t c) {
        uint64_t v;
        if (constantOf(d, c, &v)) return constant(d->bit_size == 16 ? bitsOf(halfValue(uint32_t(v))) : uint32_t(v));
        Value& x = of(d, c);
        if (d->bit_size != 16) return x.bits == kNoSlot ? constant(0) : x.bits;
        if (x.flt == kNoSlot) return x.bits == kNoSlot ? constant(0) : unary(kH2f, x.bits);
        return x.flt;
    }
    uint32_t bits(const nir_alu_src& s) { return bits(s.src.ssa, s.swizzle[0]); }
    uint32_t flt(const nir_alu_src& s) { return flt(s.src.ssa, s.swizzle[0]); }
    uint32_t bits(const nir_src& s, uint32_t c = 0) { return bits(s.ssa, c); }
    uint32_t flt(const nir_src& s, uint32_t c = 0) { return flt(s.ssa, c); }

    // a component defined: as bits, or as a float (a half's other form made where somebody looks at it)
    void setBits(const nir_def* d, uint32_t c, uint32_t v) {
        Value& x = of(d, c);
        x.bits = v;
        if (d->bit_size == 16 && (needs[indexOf(d, c)] & kNeedFloat)) x.flt = unary(kH2f, v);
    }
    void setFloat(const nir_def* d, uint32_t c, uint32_t v) {
        Value& x = of(d, c);
        if (d->bit_size != 16) {
            x.bits = v;
            return;
        }
        x.flt = v;
        if (needs[indexOf(d, c)] & kNeedBits) x.bits = unary(kF2h, v);
    }
    // a signed value of fewer bits, as the 32-bit one
    uint32_t extended(const nir_alu_src& s) {
        const uint32_t v = bits(s);
        return s.src.ssa->bit_size == 8 ? unary(kSext8, v) : s.src.ssa->bit_size == 16 ? unary(kSext16, v) : v;
    }
    uint32_t narrowed(uint32_t v, unsigned size) { return size >= 32 ? v : withNumber(kIandI, v, size == 1 ? 1 : (1u << size) - 1); }

    // --- what looks at a value and how ---
    static bool passes(nir_op op) { return op == nir_op_mov || op == nir_op_bcsel; }
    bool look(const nir_def* d, uint32_t c, uint8_t how) {
        uint8_t& n = needs[indexOf(d, c)];
        const uint8_t was = n;
        n |= how;
        return n != was;
    }
    void lookAll(const nir_def* d, uint8_t how) {
        for (uint32_t c = 0; c < d->num_components; c++) look(d, c, how);
    }
    static bool isFloat(nir_alu_type t) { return nir_alu_type_get_base_type(t) == nir_type_float; }

    void findNeeds() {
        // the readers of a 16-bit register decide what it holds, and what it holds decides how its writers look at theirs:
        // all as bits first, then the registers nobody reads as bits as floats, until nothing changes
        floatRegister.assign(impl->ssa_alloc, 0);
        for (uint32_t round = 0; round < 8; round++) {
            std::fill(needs.begin(), needs.end(), 0);
            std::vector<uint8_t> readAsBits(impl->ssa_alloc, 0);
            nir_foreach_block_reverse(block, impl) {
                if (nir_if* f = nir_block_get_following_if(block)) look(f->condition.ssa, 0, kNeedBits);
                nir_foreach_instr_reverse(instr, block) {
                    if (instr->type == nir_instr_type_alu) {
                        nir_alu_instr* a = nir_instr_as_alu(instr);
                        for (uint32_t s = 0; s < nir_op_infos[a->op].num_inputs; s++) {
                            uint8_t how = isFloat(nir_op_infos[a->op].input_types[s]) ? kNeedFloat : kNeedBits;
                            if (passes(a->op) && !(a->op == nir_op_bcsel && s == 0)) how = needs[indexOf(&a->def, 0)];
                            look(a->src[s].src.ssa, a->src[s].swizzle[0], how);
                        }
                    } else if (instr->type == nir_instr_type_tex) {
                        nir_tex_instr* t = nir_instr_as_tex(instr);
                        for (uint32_t s = 0; s < t->num_srcs; s++) lookAll(t->src[s].src.ssa, isFloat(nir_tex_instr_src_type(t, s)) ? kNeedFloat : kNeedBits);
                    } else if (instr->type == nir_instr_type_intrinsic) {
                        nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
                        const uint32_t sources = nir_intrinsic_infos[in->intrinsic].num_srcs;
                        for (uint32_t s = 0; s < sources; s++) {
                            uint8_t how = kNeedBits;
                            switch (in->intrinsic) {
                            case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
                            case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse:
                                how = kNeedFloat;
                                break;
                            case nir_intrinsic_store_output: how = s == 0 && isFloat(nir_intrinsic_src_type(in)) ? kNeedFloat : kNeedBits; break;
                            case nir_intrinsic_image_store: how = s == 3 && isFloat(nir_intrinsic_src_type(in)) ? kNeedFloat : kNeedBits; break;
                            case nir_intrinsic_reduce: case nir_intrinsic_inclusive_scan: case nir_intrinsic_exclusive_scan:
                                how = isFloat(nir_op_infos[nir_intrinsic_reduction_op(in)].input_types[0]) ? kNeedFloat : kNeedBits;
                                break;
                            case nir_intrinsic_store_reg: how = s == 0 && floatRegister[in->src[1].ssa->index] ? kNeedFloat : kNeedBits; break;
                            case nir_intrinsic_load_reg:
                                for (uint32_t c = 0; c < in->def.num_components; c++) {
                                    if (needs[indexOf(&in->def, c)] & kNeedBits) readAsBits[in->src[0].ssa->index] = 1;
                                }
                                break;
                            default: break;
                            }
                            lookAll(in->src[s].ssa, how);
                        }
                    }
                }
            }
            bool changed = false;
            nir_foreach_reg_decl(decl, impl) {
                const uint8_t f = nir_intrinsic_bit_size(decl) == 16 && !readAsBits[decl->def.index];
                changed = changed || f != floatRegister[decl->def.index];
                floatRegister[decl->def.index] = f;
            }
            if (!changed) break;
        }
    }

    bool uniformSources(nir_instr* instr) {
        struct State {
            Selector* s;
            bool all;
        } state{this, true};
        nir_foreach_src(instr, [](nir_src* src, void* p) {
            State* st = static_cast<State*>(p);
            if (src->ssa->parent_instr->type != nir_instr_type_load_const && !st->s->uniform[src->ssa->index]) st->all = false;
            return true;
        }, &state);
        return state.all;
    }
    // whether INSTR gives every lane of a draw the same, and may be worked out before any of them
    bool isUniform(nir_instr* instr) {
        switch (instr->type) {
        case nir_instr_type_alu: return uniformSources(instr);
        case nir_instr_type_intrinsic: {
            nir_intrinsic_instr* in = nir_instr_as_intrinsic(instr);
            if (drawConstant(in->intrinsic)) return true;
            switch (in->intrinsic) {
            case nir_intrinsic_load_ubo: case nir_intrinsic_load_constant: case nir_intrinsic_get_ssbo_size: case nir_intrinsic_image_size:
                return uniformSources(instr);
            default: return false;
            }
        }
        case nir_instr_type_tex: {
            nir_tex_instr* t = nir_instr_as_tex(instr);
            return (t->op == nir_texop_txs || t->op == nir_texop_query_levels || t->op == nir_texop_texture_samples) && uniformSources(instr);
        }
        default: return false;
        }
    }

    // --- arithmetic ---
    void alu(nir_alu_instr* a) {
        const nir_def* d = &a->def;
        const nir_alu_src* s = a->src;
        const unsigned from = s[0].src.ssa->bit_size;
        auto f1 = [&](Op op) { setFloat(d, 0, unary(op, flt(s[0]))); };
        auto f2 = [&](Op op) { setFloat(d, 0, binary(op, flt(s[0]), flt(s[1]))); };
        auto b2 = [&](Op op) { setBits(d, 0, binary(op, bits(s[0]), bits(s[1]))); };
        auto b1 = [&](Op op) { setBits(d, 0, unary(op, bits(s[0]))); };
        auto compare = [&](Op op) { setBits(d, 0, binary(op, flt(s[0]), flt(s[1]))); };
        auto number = [&](uint32_t which, uint32_t* n) {
            uint64_t v;
            if (!constantOf(s[which].src.ssa, s[which].swizzle[0], &v)) return false;
            *n = uint32_t(v);
            return true;
        };
        auto immediate = [&](Op with, Op without, bool either) {
            uint32_t n;
            if (number(1, &n)) return setBits(d, 0, withNumber(with, bits(s[0]), n));
            if (either && number(0, &n)) return setBits(d, 0, withNumber(with, bits(s[1]), n));
            b2(without);
        };
        if (d->bit_size == 64 || from == 64) {
            switch (a->op) {
            case nir_op_vec2: case nir_op_vec3: case nir_op_vec4:
                for (uint32_t c = 0; c < d->num_components; c++) {
                    of(d, c).bits = bits(s[c]), of(d, c).high = high(s[c].src.ssa, s[c].swizzle[0]);
                }
                return;
            case nir_op_mov:
                of(d, 0).bits = bits(s[0]), of(d, 0).high = high(s[0].src.ssa, s[0].swizzle[0]);
                return;
            case nir_op_bcsel: {
                const uint32_t c = bits(s[0]), x = fresh(), y = fresh();
                emit(kSelect, {x, c, bits(s[1]), bits(s[2])});
                emit(kSelect, {y, c, high(s[1].src.ssa, s[1].swizzle[0]), high(s[2].src.ssa, s[2].swizzle[0])});
                of(d, 0).bits = x, of(d, 0).high = y;
                return;
            }
            case nir_op_pack_64_2x32_split: of(d, 0).bits = bits(s[0]), of(d, 0).high = bits(s[1]); return;
            case nir_op_pack_64_2x32: of(d, 0).bits = bits(s[0].src.ssa, s[0].swizzle[0]), of(d, 0).high = bits(s[0].src.ssa, s[0].swizzle[1]); return;
            case nir_op_unpack_64_2x32_split_x: setBits(d, 0, bits(s[0])); return;
            case nir_op_unpack_64_2x32_split_y: setBits(d, 0, high(s[0].src.ssa, s[0].swizzle[0])); return;
            case nir_op_unpack_64_2x32: setBits(d, 0, bits(s[0])), setBits(d, 1, high(s[0].src.ssa, s[0].swizzle[0])); return;
            case nir_op_u2u32: case nir_op_i2i32: setBits(d, 0, bits(s[0])); return;
            case nir_op_u2u16: case nir_op_i2i16: case nir_op_u2u8: case nir_op_i2i8: setBits(d, 0, narrowed(bits(s[0]), d->bit_size)); return;
            case nir_op_u2u64: of(d, 0).bits = bits(s[0]), of(d, 0).high = constant(0); return;
            case nir_op_i2i64: of(d, 0).bits = extended(s[0]), of(d, 0).high = withNumber(kIshrI, of(d, 0).bits, 31); return;
            case nir_op_uclz: {
                const nir_def* v = s[0].src.ssa;
                const uint32_t h = high(v, s[0].swizzle[0]), top = binary(kIsub, constant(31), unary(kUfindMsb, h));
                const uint32_t low = binary(kIsub, constant(63), unary(kUfindMsb, bits(s[0]))), x = fresh();
                emit(kSelect, {x, binary(kIne, h, constant(0)), top, low});
                return setBits(d, 0, x);
            }
            default: no(std::string("a 64-bit ") + nir_op_infos[a->op].name); return;
            }
        }
        switch (a->op) {
        case nir_op_mov: {
            // (two names of one value: nothing is moved)
            Value& x = of(d, 0);
            uint64_t v;
            if (constantOf(s[0].src.ssa, s[0].swizzle[0], &v)) {
                x.bits = bits(s[0]);
                if (d->bit_size == 16) x.flt = flt(s[0]);
            } else {
                x = of(s[0].src.ssa, s[0].swizzle[0]);
            }
            return;
        }
        case nir_op_vec2: case nir_op_vec3: case nir_op_vec4: case nir_op_vec5: case nir_op_vec8: case nir_op_vec16:
            for (uint32_t c = 0; c < d->num_components; c++) {
                uint64_t v;
                const nir_def* from_ = s[c].src.ssa;
                Value& x = of(d, c);
                if (constantOf(from_, s[c].swizzle[0], &v)) {
                    x.bits = bits(from_, s[c].swizzle[0]);
                    if (d->bit_size == 16) x.flt = flt(from_, s[c].swizzle[0]);
                } else {
                    x = of(from_, s[c].swizzle[0]);
                }
            }
            return;
        case nir_op_bcsel: {
            const uint8_t n = needs[indexOf(d, 0)];
            const uint32_t c = bits(s[0]);
            if (d->bit_size == 16 && (n & kNeedFloat)) {
                const uint32_t x = fresh();
                emit(kSelect, {x, c, flt(s[1]), flt(s[2])});
                of(d, 0).flt = x;
                if (!(n & kNeedBits)) return;
            }
            const uint32_t x = fresh();
            emit(kSelect, {x, c, bits(s[1]), bits(s[2])});
            of(d, 0).bits = x;
            return;
        }
        case nir_op_fadd: return f2(kFadd);
        case nir_op_fsub: return f2(kFsub);
        case nir_op_fmul: return f2(kFmul);
        case nir_op_fdiv: return f2(kFdiv);
        case nir_op_fmin: return f2(kFmin);
        case nir_op_fmax: return f2(kFmax);
        case nir_op_ffma: {
            const uint32_t x = fresh();
            emit(kFfma, {x, flt(s[0]), flt(s[1]), flt(s[2])});
            return setFloat(d, 0, x);
        }
        case nir_op_fneg: return f1(kFneg);
        case nir_op_fabs: return f1(kFabs);
        case nir_op_fsat: return f1(kFsat);
        case nir_op_fsqrt: return f1(kFsqrt);
        case nir_op_frsq: return f1(kFrsq);
        case nir_op_frcp: return f1(kFrcp);
        case nir_op_ffloor: return f1(kFfloor);
        case nir_op_fceil: return f1(kFceil);
        case nir_op_ftrunc: return f1(kFtrunc);
        case nir_op_fround_even: return f1(kFround);
        case nir_op_ffract: return f1(kFfract);
        case nir_op_fsign: return f1(kFsign);
        case nir_op_fexp2: return f1(kFexp2);
        case nir_op_flog2: return f1(kFlog2);
        case nir_op_fsin: return f1(kFsin);
        case nir_op_fcos: return f1(kFcos);
        case nir_op_f2f16: case nir_op_f2f16_rtne: case nir_op_f2f16_rtz: case nir_op_f2fmp: case nir_op_f2f32:
        case nir_op_fquantize2f16:
            return setFloat(d, 0, flt(s[0]));
        case nir_op_flt: return compare(kFlt);
        case nir_op_fge: return compare(kFge);
        case nir_op_feq: return compare(kFeq);
        case nir_op_fneu: return compare(kFneu);
        case nir_op_iadd: return immediate(kIaddI, kIadd, true);
        case nir_op_isub: return b2(kIsub);
        case nir_op_imul: case nir_op_amul: return b2(kImul);
        case nir_op_idiv: return b2(kIdiv);
        case nir_op_irem: return b2(kIrem);
        case nir_op_imod: return b2(kImod);
        case nir_op_udiv: return b2(kUdiv);
        case nir_op_umod: return b2(kUmod);
        case nir_op_ineg: return b1(kIneg);
        case nir_op_iabs: return b1(kIabs);
        case nir_op_imin: return b2(kImin);
        case nir_op_imax: return b2(kImax);
        case nir_op_umin: return b2(kUmin);
        case nir_op_umax: return b2(kUmax);
        case nir_op_ilt: return b2(kIlt);
        case nir_op_ige: return b2(kIge);
        case nir_op_ult: return b2(kUlt);
        case nir_op_uge: return b2(kUge);
        case nir_op_ieq: return b2(kIeq);
        case nir_op_ine: return b2(kIne);
        case nir_op_iand: return d->bit_size == 1 ? b2(kIand) : immediate(kIandI, kIand, true);
        case nir_op_ior: return b2(kIor);
        case nir_op_ixor: return b2(kIxor);
        case nir_op_inot: return b1(kInot);
        case nir_op_ishl: return immediate(kIshlI, kIshl, false);
        case nir_op_ishr: return immediate(kIshrI, kIshr, false);
        case nir_op_ushr: return immediate(kUshrI, kUshr, false);
        case nir_op_imul_high: return b2(kImulHigh);
        case nir_op_umul_high: return b2(kUmulHigh);
        case nir_op_bit_count: return b1(kBitCount);
        case nir_op_bitfield_reverse: {
            const uint32_t v = unary(kBitReverse, bits(s[0]));
            return setBits(d, 0, from < 32 ? withNumber(kUshrI, v, 32 - from) : v);
        }
        case nir_op_ufind_msb: return b1(kUfindMsb);
        case nir_op_ifind_msb: return setBits(d, 0, unary(kIfindMsb, extended(s[0])));
        case nir_op_find_lsb: return b1(kFindLsb);
        case nir_op_uclz: {
            // 31 less the highest bit set (32 for none, the highest then being -1), less the bits the value has not
            const uint32_t v = unary(kUfindMsb, bits(s[0]));
            return setBits(d, 0, binary(kIsub, constant(from - 1), v));
        }
        case nir_op_b2f16: case nir_op_b2f32: return setFloat(d, 0, withNumber(kIandI, bits(s[0]), bitsOf(1.0f)));
        case nir_op_b2i8: case nir_op_b2i16: case nir_op_b2i32: return setBits(d, 0, withNumber(kIandI, bits(s[0]), 1));
        case nir_op_b2b1: return setBits(d, 0, binary(kIne, bits(s[0]), constant(0)));
        case nir_op_b2b32: return setBits(d, 0, bits(s[0]));
        case nir_op_i2f16: case nir_op_i2f32: case nir_op_i2fmp: return setFloat(d, 0, unary(kI2f, extended(s[0])));
        case nir_op_u2f16: case nir_op_u2f32: case nir_op_u2fmp: return setFloat(d, 0, unary(kU2f, bits(s[0])));
        case nir_op_f2i8: case nir_op_f2i16: case nir_op_f2i32: case nir_op_f2imp: return setBits(d, 0, narrowed(unary(kF2i, flt(s[0])), d->bit_size));
        case nir_op_f2u8: case nir_op_f2u16: case nir_op_f2u32: case nir_op_f2ump: return setBits(d, 0, narrowed(unary(kF2u, flt(s[0])), d->bit_size));
        case nir_op_u2u8: case nir_op_u2u16: case nir_op_u2u32: case nir_op_i2imp:
            return setBits(d, 0, d->bit_size >= from ? bits(s[0]) : narrowed(bits(s[0]), d->bit_size));
        case nir_op_i2i8: case nir_op_i2i16: case nir_op_i2i32:
            return setBits(d, 0, narrowed(d->bit_size > from ? extended(s[0]) : bits(s[0]), d->bit_size));
        case nir_op_pack_half_2x16_split:
            return setBits(d, 0, binary(kIor, unary(kF2h, flt(s[0])), withNumber(kIshlI, unary(kF2h, flt(s[1])), 16)));
        case nir_op_unpack_half_2x16_split_x: return setFloat(d, 0, unary(kH2f, withNumber(kIandI, bits(s[0]), 0xffff)));
        case nir_op_unpack_half_2x16_split_y: return setFloat(d, 0, unary(kH2f, withNumber(kUshrI, bits(s[0]), 16)));
        case nir_op_pack_32_2x16_split: return setBits(d, 0, binary(kIor, bits(s[0]), withNumber(kIshlI, bits(s[1]), 16)));
        case nir_op_pack_32_2x16: {
            const nir_def* v = s[0].src.ssa;
            return setBits(d, 0, binary(kIor, bits(v, s[0].swizzle[0]), withNumber(kIshlI, bits(v, s[0].swizzle[1]), 16)));
        }
        case nir_op_unpack_32_2x16_split_x: return setBits(d, 0, withNumber(kIandI, bits(s[0]), 0xffff));
        case nir_op_unpack_32_2x16_split_y: return setBits(d, 0, withNumber(kUshrI, bits(s[0]), 16));
        case nir_op_unpack_32_2x16:
            setBits(d, 0, withNumber(kIandI, bits(s[0]), 0xffff));
            return setBits(d, 1, withNumber(kUshrI, bits(s[0]), 16));
        case nir_op_pack_32_4x8: case nir_op_pack_32_4x8_split: {
            uint32_t v = kNoSlot;
            for (uint32_t c = 0; c < 4; c++) {
                uint32_t b = a->op == nir_op_pack_32_4x8 ? bits(s[0].src.ssa, s[0].swizzle[c]) : bits(s[c]);
                if (c != 0) b = withNumber(kIshlI, b, 8 * c);
                v = v == kNoSlot ? b : binary(kIor, v, b);
            }
            return setBits(d, 0, v);
        }
        case nir_op_unpack_32_4x8:
            for (uint32_t c = 0; c < 4; c++) setBits(d, c, withNumber(kIandI, c ? withNumber(kUshrI, bits(s[0]), 8 * c) : bits(s[0]), 0xff));
            return;
        case nir_op_ldexp: {
            // 2^n in two halves, so that neither leaves a float's range
            const uint32_t n = binary(kImax, binary(kImin, bits(s[1]), constant(254)), constant(uint32_t(-252)));
            const uint32_t half = withNumber(kIshrI, n, 1), rest = binary(kIsub, n, half);
            auto power = [&](uint32_t e) { return withNumber(kIshlI, withNumber(kIaddI, e, 127), 23); };
            return setFloat(d, 0, binary(kFmul, binary(kFmul, flt(s[0]), power(half)), power(rest)));
        }
        default: no(std::string("the operation ") + nir_op_infos[a->op].name); return;
        }
    }

    // --- textures ---
    void texture(nir_tex_instr* t) {
        uint32_t coordinate[5], shown = 0;
        for (uint32_t& c : coordinate) c = kNoSlot;
        uint32_t lod = kNoSlot, reference = kNoSlot, sample = kNoSlot, dx[3] = {kNoSlot, kNoSlot, kNoSlot}, dy[3] = {kNoSlot, kNoSlot, kNoSlot},
                 offset[3] = {kNoSlot, kNoSlot, kNoSlot};
        const bool whole = t->op == nir_texop_txf || t->op == nir_texop_txf_ms;
        for (uint32_t i = 0; i < t->num_srcs; i++) {
            const nir_src& s = t->src[i].src;
            const uint32_t n = std::min<uint32_t>(s.ssa->num_components, 4);
            switch (t->src[i].src_type) {
            case nir_tex_src_coord:
                for (uint32_t c = 0; c < n; c++) coordinate[c] = whole ? bits(s, c) : flt(s, c);
                shown = n;
                break;
            case nir_tex_src_lod: lod = whole || t->op == nir_texop_txs ? bits(s) : flt(s); break;
            case nir_tex_src_bias: lod = flt(s); break;
            case nir_tex_src_comparator: reference = flt(s); break;
            case nir_tex_src_ms_index: sample = bits(s); break;
            case nir_tex_src_ddx: for (uint32_t c = 0; c < std::min(n, 3u); c++) dx[c] = flt(s, c); break;
            case nir_tex_src_ddy: for (uint32_t c = 0; c < std::min(n, 3u); c++) dy[c] = flt(s, c); break;
            case nir_tex_src_offset:
                for (uint32_t c = 0; c < std::min(n, 3u); c++) {
                    offset[c] = bits(s, c);
                    if (s.ssa->bit_size == 16) offset[c] = unary(kSext16, offset[c]);
                }
                break;
            default: no("a texture read with source " + std::to_string(int(t->src[i].src_type))); return;
            }
        }
        uint32_t dim;
        switch (t->sampler_dim) {
        case GLSL_SAMPLER_DIM_1D: dim = kTexDim1D; break;
        case GLSL_SAMPLER_DIM_2D: dim = kTexDim2D; break;
        case GLSL_SAMPLER_DIM_3D: dim = kTexDim3D; break;
        case GLSL_SAMPLER_DIM_CUBE: dim = kTexDimCube; break;
        case GLSL_SAMPLER_DIM_MS: dim = kTexDimMS; break;
        default: no("a texture of this dimension"); return;
        }
        const nir_def* d = &t->def;
        if (t->op == nir_texop_txs) {
            uint32_t v[3] = {kNoSlot, kNoSlot, kNoSlot};
            for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 3); c++) v[c] = fresh();
            emit(kTexSize, {v[0], v[1], v[2], t->texture_index, lod});
            for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 3); c++) setBits(d, c, v[c]);
            return;
        }
        if (t->op == nir_texop_query_levels || t->op == nir_texop_texture_samples) {
            const uint32_t v = fresh();
            emit(t->op == nir_texop_query_levels ? kTexLevels : kTexSamples, {v, t->texture_index});
            return setBits(d, 0, v);
        }
        if (t->op == nir_texop_lod) {
            const uint32_t x = fresh(), y = fresh();
            emit(kTexLod, {x, y, t->texture_index, t->sampler_index, dim << kTexDimShift, coordinate[0], coordinate[1], dim == kTexDim2D ? kNoSlot : coordinate[2]});
            setFloat(d, 0, x);
            if (d->num_components > 1) setFloat(d, 1, y);
            return;
        }
        uint32_t flagsOf = dim << kTexDimShift | (t->is_array ? kTexArray : 0) | (t->is_shadow ? kTexShadow : 0);
        const bool fragment = nir->info.stage == MESA_SHADER_FRAGMENT;
        switch (t->op) {
        case nir_texop_tex: flagsOf |= fragment ? kTexSample : kTexLevel; break;
        case nir_texop_txb: flagsOf |= fragment ? kTexBias : kTexLevel; break;
        case nir_texop_txl: flagsOf |= kTexLevel; break;
        case nir_texop_txd: flagsOf |= kTexGrad; break;
        case nir_texop_txf: flagsOf |= kTexFetch; break;
        case nir_texop_txf_ms: flagsOf |= kTexFetchMs; break;
        case nir_texop_tg4: flagsOf |= kTexGather | t->component << kTexComponentShift; break;
        default: no("the texture operation " + std::to_string(int(t->op))); return;
        }
        uint32_t layer = kNoSlot;
        if (t->is_array && shown != 0) {
            layer = coordinate[shown - 1];
            coordinate[shown - 1] = kNoSlot;
        }
        const bool flt32 = isFloat(t->dest_type);
        if (!flt32) flagsOf |= kTexIntegerResult;
        uint32_t v[4] = {kNoSlot, kNoSlot, kNoSlot, kNoSlot};
        for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 4); c++) {
            if (needs[indexOf(d, c)] != 0) v[c] = fresh();
        }
        emit(kTex, {v[0], v[1], v[2], v[3], t->texture_index, t->op == nir_texop_txf || t->op == nir_texop_txf_ms ? 0 : t->sampler_index, flagsOf,
                    coordinate[0], coordinate[1], coordinate[2], layer, lod, reference, dx[0], dx[1], dx[2], dy[0], dy[1], dy[2], offset[0], offset[1], offset[2], sample});
        for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 4); c++) {
            if (v[c] == kNoSlot) continue;
            if (flt32) setFloat(d, c, v[c]);
            else setBits(d, c, narrowed(v[c], d->bit_size));
        }
    }

    // --- memory, inputs, outputs and the rest ---
    // a byte offset as a value and a number added to it
    void offsetOf(const nir_src& s, uint32_t* slot, uint32_t* number) {
        const nir_def* d = s.ssa;
        uint64_t v;
        *number = 0;
        if (constantOf(d, 0, &v)) {
            *slot = constant(0), *number = uint32_t(v);
            return;
        }
        if (d->parent_instr->type == nir_instr_type_alu) {
            nir_alu_instr* a = nir_instr_as_alu(d->parent_instr);
            for (uint32_t k = 0; k < 2 && a->op == nir_op_iadd && d->bit_size == 32; k++) {
                if (constantOf(a->src[k].src.ssa, a->src[k].swizzle[0], &v)) {
                    *slot = bits(a->src[1 - k]), *number = uint32_t(v);
                    return;
                }
            }
        }
        *slot = bits(s);
    }
    bool bufferOf(const nir_src& s, uint32_t* index) {
        uint64_t v;
        if (!constantOf(s.ssa, 0, &v) || v >= 32) return no("a buffer chosen at run time");
        *index = uint32_t(v);
        return true;
    }
    template <typename F>
    void loads(const nir_def* d, const F& load) {
        const unsigned bytes = d->bit_size == 1 ? 4 : d->bit_size / 8;
        for (uint32_t c = 0; c < d->num_components; c++) {
            if (needs[indexOf(d, c)] == 0) continue;
            if (bytes == 8) {
                of(d, c).bits = load(8 * c, 4), of(d, c).high = load(8 * c + 4, 4);
            } else {
                setBits(d, c, load(bytes * c, bytes));
            }
        }
    }
    template <typename F>
    void stores(const nir_src& s, uint32_t mask, const F& store) {
        const unsigned bytes = s.ssa->bit_size == 1 ? 4 : s.ssa->bit_size / 8;
        for (uint32_t c = 0; c < s.ssa->num_components; c++) {
            if (!(mask >> c & 1)) continue;
            if (bytes == 8) {
                store(8 * c, 4, bits(s, c)), store(8 * c + 4, 4, high(s.ssa, c));
            } else {
                store(bytes * c, bytes, bits(s, c));
            }
        }
    }
    static bool atomicOf(nir_atomic_op op, uint32_t* out) {
        switch (op) {
        case nir_atomic_op_iadd: *out = kAtomicAdd; return true;
        case nir_atomic_op_imin: *out = kAtomicImin; return true;
        case nir_atomic_op_umin: *out = kAtomicUmin; return true;
        case nir_atomic_op_imax: *out = kAtomicImax; return true;
        case nir_atomic_op_umax: *out = kAtomicUmax; return true;
        case nir_atomic_op_iand: *out = kAtomicAnd; return true;
        case nir_atomic_op_ior: *out = kAtomicOr; return true;
        case nir_atomic_op_ixor: *out = kAtomicXor; return true;
        case nir_atomic_op_xchg: *out = kAtomicXchg; return true;
        case nir_atomic_op_cmpxchg: *out = kAtomicCmpxchg; return true;
        case nir_atomic_op_fadd: *out = kAtomicFadd; return true;
        case nir_atomic_op_fmin: *out = kAtomicFmin; return true;
        case nir_atomic_op_fmax: *out = kAtomicFmax; return true;
        default: return false;
        }
    }
    static bool reductionOf(nir_op op, uint32_t* out) {
        switch (op) {
        case nir_op_iadd: *out = kRedIadd; return true;
        case nir_op_fadd: *out = kRedFadd; return true;
        case nir_op_imul: *out = kRedImul; return true;
        case nir_op_fmul: *out = kRedFmul; return true;
        case nir_op_imin: *out = kRedImin; return true;
        case nir_op_imax: *out = kRedImax; return true;
        case nir_op_umin: *out = kRedUmin; return true;
        case nir_op_umax: *out = kRedUmax; return true;
        case nir_op_fmin: *out = kRedFmin; return true;
        case nir_op_fmax: *out = kRedFmax; return true;
        case nir_op_iand: *out = kRedAnd; return true;
        case nir_op_ior: *out = kRedOr; return true;
        case nir_op_ixor: *out = kRedXor; return true;
        default: return false;
        }
    }
    uint32_t system(uint32_t which) {
        const uint32_t v = fresh();
        emit(kSystem, {v, which});
        return v;
    }
    void systems(const nir_def* d, uint32_t which) {
        for (uint32_t c = 0; c < d->num_components; c++) {
            if (needs[indexOf(d, c)] == 0) continue;
            setBits(d, c, narrowed(system(which + c), d->bit_size == 1 ? 32 : d->bit_size));
        }
    }

    void input(nir_intrinsic_instr* in, const nir_src& offset, const nir_intrinsic_instr* barycentric) {
        uint64_t more;
        if (!constantOf(offset.ssa, 0, &more)) {
            no("an input chosen at run time");
            return;
        }
        const nir_io_semantics sem = nir_intrinsic_io_semantics(in);
        const uint32_t location = sem.location + uint32_t(more), from = nir_intrinsic_component(in);
        const nir_def* d = &in->def;
        const bool asFloat = isFloat(nir_intrinsic_dest_type(in));
        for (uint32_t c = 0; c < d->num_components; c++) {
            if (needs[indexOf(d, c)] == 0) continue;
            uint32_t v;
            if (nir->info.stage == MESA_SHADER_VERTEX) {
                const uint32_t a = location - VERT_ATTRIB_GENERIC0;
                if (location < VERT_ATTRIB_GENERIC0 || a >= kMaxVertexAttributes) {
                    no("vertex input " + std::to_string(location));
                    return;
                }
                facts->attributes |= 1u << a;
                v = fresh();
                emit(kAttribute, {v, 4 * a + from + c});
            } else if (location == VARYING_SLOT_POS) {
                facts->fragCoord = true;
                v = system(kSysFragX + from + c);
            } else if (location == VARYING_SLOT_PNTC) {
                v = from + c < 2 ? system(kSysPointX + from + c) : constant(from + c == 3 ? bitsOf(1.0f) : 0);
            } else if (location == VARYING_SLOT_PRIMITIVE_ID) {
                facts->primitiveId = true;
                v = system(kSysPrimitiveId);
            } else if (location == VARYING_SLOT_LAYER || location == VARYING_SLOT_VIEWPORT) {
                v = location == VARYING_SLOT_LAYER ? system(kSysLayer) : constant(0);
            } else if (location == VARYING_SLOT_FACE) {
                facts->frontFace = true;
                v = system(kSysFrontFace);
            } else if (location >= VARYING_SLOT_VAR0 && location < VARYING_SLOT_VAR0 + kMaxVaryings) {
                const uint32_t n = location - VARYING_SLOT_VAR0, which = 4 * n + from + c;
                facts->varyings[n] |= uint8_t(1u << (from + c));
                v = fresh();
                if (barycentric == nullptr) {
                    facts->flat |= 1u << n;
                    emit(kVarying, {v, which, kFlat});
                } else {
                    const uint32_t how = nir_intrinsic_interp_mode(barycentric) == INTERP_MODE_NOPERSPECTIVE ? kLinear : kPerspective;
                    if (barycentric->intrinsic == nir_intrinsic_load_barycentric_at_offset) {
                        emit(kVaryingAt, {v, which, how, flt(barycentric->src[0], 0), flt(barycentric->src[0], 1)});
                    } else {
                        emit(kVarying, {v, which, how});
                    }
                }
            } else {
                no("fragment input " + std::to_string(location));
                return;
            }
            // (a varying crosses at 32 bits, whatever the stage declared)
            if (d->bit_size == 16 && asFloat) setFloat(d, c, v);
            else setBits(d, c, narrowed(v, d->bit_size == 1 ? 32 : d->bit_size));
        }
    }

    void output(nir_intrinsic_instr* in) {
        uint64_t more;
        if (!constantOf(in->src[1].ssa, 0, &more)) {
            no("an output chosen at run time");
            return;
        }
        const nir_io_semantics sem = nir_intrinsic_io_semantics(in);
        const uint32_t location = sem.location + uint32_t(more), from = nir_intrinsic_component(in), mask = nir_intrinsic_write_mask(in);
        const nir_def* s = in->src[0].ssa;
        const nir_alu_type type = nir_intrinsic_src_type(in);
        for (uint32_t c = 0; c < s->num_components; c++) {
            if (!(mask >> c & 1)) continue;
            uint32_t v = isFloat(type) ? flt(s, c) : bits(s, c);
            if (!isFloat(type) && nir_alu_type_get_base_type(type) == nir_type_int && s->bit_size < 32 && s->bit_size > 1) v = unary(s->bit_size == 8 ? kSext8 : kSext16, v);
            const uint32_t at_ = from + c;
            uint32_t which = kNoSlot;
            if (nir->info.stage == MESA_SHADER_VERTEX) {
                if (location == VARYING_SLOT_POS) facts->position = true, which = kOutPosition + at_;
                else if (location == VARYING_SLOT_PSIZ) facts->pointSize = true, which = kOutPointSize;
                else if (location == VARYING_SLOT_LAYER) facts->layer = true, which = kOutLayer;
                else if (location == VARYING_SLOT_VIEWPORT) facts->viewport = true, which = kOutViewport;
                else if (location == VARYING_SLOT_CLIP_DIST0 || location == VARYING_SLOT_CLIP_DIST1) {
                    const uint32_t n = 4 * (location - VARYING_SLOT_CLIP_DIST0) + at_;
                    facts->clip |= uint8_t(1u << n), which = kOutClip + n;
                } else if (location >= VARYING_SLOT_VAR0 && location < VARYING_SLOT_VAR0 + kMaxVaryings) {
                    const uint32_t n = location - VARYING_SLOT_VAR0;
                    facts->varyings[n] |= uint8_t(1u << at_);
                    which = kOutVaryings + 4 * n + at_;
                }
            } else {
                if (sem.dual_source_blend_index != 0) facts->dualSource = true, which = kOutDualSource + at_;
                else if (location == FRAG_RESULT_COLOR) facts->colors[0] |= uint8_t(1u << at_), which = kOutColors + at_;
                else if (location >= FRAG_RESULT_DATA0 && location < FRAG_RESULT_DATA0 + kMaxColorOutputs) {
                    facts->colors[location - FRAG_RESULT_DATA0] |= uint8_t(1u << at_);
                    which = kOutColors + 4 * (location - FRAG_RESULT_DATA0) + at_;
                } else if (location == FRAG_RESULT_DEPTH) facts->depth = true, flags |= kWritesDepth, which = kOutDepth;
                else if (location == FRAG_RESULT_STENCIL) facts->stencil = true, which = kOutStencil;
                else if (location == FRAG_RESULT_SAMPLE_MASK) facts->sampleMask = true, flags |= kWritesSampleMask, which = kOutSampleMask;
            }
            if (which == kNoSlot) {
                no("output " + std::to_string(location));
                return;
            }
            emit(kOutput, {which, v});
        }
    }

    void intrinsic(nir_intrinsic_instr* in) {
        const nir_def* d = &in->def;
        uint32_t index, slot, number;
        auto lanes = [&](Op op) {
            for (uint32_t c = 0; c < d->num_components; c++) setBits(d, c, unary(op, bits(in->src[0], c)));
        };
        switch (in->intrinsic) {
        case nir_intrinsic_decl_reg: return;   // (given its values before)
        case nir_intrinsic_load_reg: {
            const nir_def* r = in->src[0].ssa;
            for (uint32_t c = 0; c < d->num_components; c++) {
                const Value& from = registers[r->index][c];
                if (needs[indexOf(d, c)] == 0) continue;
                if (floatRegister[r->index]) {
                    setFloat(d, c, unary(kMov, from.bits));
                } else {
                    setBits(d, c, unary(kMov, from.bits));
                    if (from.high != kNoSlot) of(d, c).high = unary(kMov, from.high);
                }
            }
            return;
        }
        case nir_intrinsic_store_reg: {
            const nir_def* r = in->src[1].ssa;
            for (uint32_t c = 0; c < in->src[0].ssa->num_components; c++) {
                if (!(nir_intrinsic_write_mask(in) >> c & 1)) continue;
                const Value& to = registers[r->index][c];
                emit(kMerge, {to.bits, floatRegister[r->index] ? flt(in->src[0], c) : bits(in->src[0], c)});
                if (to.high != kNoSlot) emit(kMerge, {to.high, high(in->src[0].ssa, c)});
            }
            return;
        }
        case nir_intrinsic_load_ubo: {
            if (!bufferOf(in->src[0], &index)) return;
            uint64_t v;
            if (constantOf(in->src[1].ssa, 0, &v)) {
                return loads(d, [&](uint32_t more, uint32_t bytes) {
                    const uint32_t x = fresh();
                    emit(kLoadUboConst, {x, index, uint32_t(v) + more, bytes});
                    return x;
                });
            }
            offsetOf(in->src[1], &slot, &number);
            return loads(d, [&](uint32_t more, uint32_t bytes) {
                const uint32_t x = fresh();
                emit(kLoadUbo, {x, index, slot, number + more, bytes});
                return x;
            });
        }
        case nir_intrinsic_load_ssbo:
            if (!bufferOf(in->src[0], &index)) return;
            offsetOf(in->src[1], &slot, &number);
            return loads(d, [&](uint32_t more, uint32_t bytes) {
                const uint32_t x = fresh();
                emit(kLoadSsbo, {x, index, slot, number + more, bytes});
                return x;
            });
        case nir_intrinsic_store_ssbo:
            if (!bufferOf(in->src[1], &index)) return;
            flags |= kHasStores;
            offsetOf(in->src[2], &slot, &number);
            return stores(in->src[0], nir_intrinsic_write_mask(in), [&](uint32_t more, uint32_t bytes, uint32_t v) { emit(kStoreSsbo, {index, slot, number + more, bytes, v}); });
        case nir_intrinsic_load_shared: case nir_intrinsic_load_scratch: case nir_intrinsic_load_constant: {
            offsetOf(in->src[0], &slot, &number);
            if (in->intrinsic != nir_intrinsic_load_scratch) number += uint32_t(nir_intrinsic_base(in));
            const Op op = in->intrinsic == nir_intrinsic_load_shared ? kLoadShared : in->intrinsic == nir_intrinsic_load_scratch ? kLoadScratch : kLoadConstData;
            return loads(d, [&](uint32_t more, uint32_t bytes) {
                const uint32_t x = fresh();
                emit(op, {x, slot, number + more, bytes});
                return x;
            });
        }
        case nir_intrinsic_store_shared: case nir_intrinsic_store_scratch: {
            offsetOf(in->src[1], &slot, &number);
            const bool shared = in->intrinsic == nir_intrinsic_store_shared;
            if (shared) number += uint32_t(nir_intrinsic_base(in));
            return stores(in->src[0], nir_intrinsic_write_mask(in),
                          [&](uint32_t more, uint32_t bytes, uint32_t v) { emit(shared ? kStoreShared : kStoreScratch, {slot, number + more, bytes, v}); });
        }
        case nir_intrinsic_get_ssbo_size: {
            if (!bufferOf(in->src[0], &index)) return;
            const uint32_t x = fresh();
            emit(kSsboSize, {x, index});
            return setBits(d, 0, x);
        }
        case nir_intrinsic_ssbo_atomic: case nir_intrinsic_ssbo_atomic_swap: case nir_intrinsic_shared_atomic: case nir_intrinsic_shared_atomic_swap: {
            uint32_t op;
            if (!atomicOf(nir_intrinsic_atomic_op(in), &op) || d->bit_size != 32) {
                no("this atomic");
                return;
            }
            const bool ssbo = in->intrinsic == nir_intrinsic_ssbo_atomic || in->intrinsic == nir_intrinsic_ssbo_atomic_swap;
            const bool swap = in->intrinsic == nir_intrinsic_ssbo_atomic_swap || in->intrinsic == nir_intrinsic_shared_atomic_swap;
            const uint32_t s = ssbo ? 1 : 0;
            if (ssbo && !bufferOf(in->src[0], &index)) return;
            offsetOf(in->src[s], &slot, &number);
            const uint32_t x = needs[indexOf(d, 0)] ? fresh() : kNoSlot;
            // (a swap's first value is the one compared with, its second the one put there)
            const uint32_t expected = swap ? bits(in->src[s + 1]) : kNoSlot, data = bits(in->src[swap ? s + 2 : s + 1]);
            if (ssbo) {
                flags |= kHasStores;
                emit(kSsboAtomic, {x, op, index, slot, number, data, expected});
            } else {
                emit(kSharedAtomic, {x, op, slot, number + uint32_t(nir_intrinsic_base(in)), data, expected});
            }
            if (x != kNoSlot) setBits(d, 0, x);
            return;
        }
        case nir_intrinsic_image_load: {
            if (!bufferOf(in->src[0], &index)) return;
            const uint32_t n = nir_image_intrinsic_coord_components(in);
            uint32_t v[4] = {kNoSlot, kNoSlot, kNoSlot, kNoSlot}, c[3] = {kNoSlot, kNoSlot, kNoSlot};
            for (uint32_t k = 0; k < std::min(n, 3u); k++) c[k] = bits(in->src[1], k);
            for (uint32_t k = 0; k < std::min<uint32_t>(d->num_components, 4); k++) v[k] = needs[indexOf(d, k)] ? fresh() : kNoSlot;
            emit(kImageLoad, {v[0], v[1], v[2], v[3], index, c[0], c[1], c[2], kNoSlot});
            for (uint32_t k = 0; k < 4; k++) {
                if (v[k] == kNoSlot) continue;
                if (isFloat(nir_intrinsic_dest_type(in))) setFloat(d, k, v[k]);
                else setBits(d, k, narrowed(v[k], d->bit_size));
            }
            return;
        }
        case nir_intrinsic_image_store: {
            if (!bufferOf(in->src[0], &index)) return;
            flags |= kHasStores;
            const uint32_t n = nir_image_intrinsic_coord_components(in);
            uint32_t v[4] = {kNoSlot, kNoSlot, kNoSlot, kNoSlot}, c[3] = {kNoSlot, kNoSlot, kNoSlot};
            for (uint32_t k = 0; k < std::min(n, 3u); k++) c[k] = bits(in->src[1], k);
            const nir_def* s = in->src[3].ssa;
            const nir_alu_type type = nir_intrinsic_src_type(in);
            for (uint32_t k = 0; k < std::min<uint32_t>(s->num_components, 4); k++) {
                v[k] = isFloat(type) ? flt(s, k) : bits(s, k);
                if (!isFloat(type) && nir_alu_type_get_base_type(type) == nir_type_int && s->bit_size == 16) v[k] = unary(kSext16, v[k]);
            }
            emit(kImageStore, {index, c[0], c[1], c[2], v[0], v[1], v[2], v[3]});
            return;
        }
        case nir_intrinsic_image_size: {
            if (!bufferOf(in->src[0], &index)) return;
            uint32_t v[3] = {kNoSlot, kNoSlot, kNoSlot};
            for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 3); c++) v[c] = fresh();
            emit(kImageSize, {v[0], v[1], v[2], index});
            for (uint32_t c = 0; c < std::min<uint32_t>(d->num_components, 3); c++) setBits(d, c, narrowed(v[c], d->bit_size));
            return;
        }

        case nir_intrinsic_load_input: return input(in, in->src[0], nullptr);
        case nir_intrinsic_load_interpolated_input: return input(in, in->src[1], nir_instr_as_intrinsic(in->src[0].ssa->parent_instr));
        case nir_intrinsic_load_barycentric_pixel: case nir_intrinsic_load_barycentric_centroid: case nir_intrinsic_load_barycentric_sample:
        case nir_intrinsic_load_barycentric_at_offset: case nir_intrinsic_load_barycentric_at_sample:
            return;   // (what reads it says how)
        case nir_intrinsic_store_output: return output(in);
        case nir_intrinsic_load_output: {
            uint64_t more;
            const nir_io_semantics sem = nir_intrinsic_io_semantics(in);
            if (!constantOf(in->src[0].ssa, 0, &more) || nir->info.stage != MESA_SHADER_FRAGMENT) {
                no("an output read back");
                return;
            }
            const uint32_t location = sem.location == FRAG_RESULT_COLOR ? uint32_t(FRAG_RESULT_DATA0) : sem.location + uint32_t(more);
            if (location < FRAG_RESULT_DATA0 || location >= FRAG_RESULT_DATA0 + kMaxColorOutputs) {
                no("output " + std::to_string(location) + " read back");
                return;
            }
            flags |= kReadsTarget;
            const bool asFloat = isFloat(nir_intrinsic_dest_type(in));
            for (uint32_t c = 0; c < d->num_components; c++) {
                if (needs[indexOf(d, c)] == 0) continue;
                const uint32_t x = fresh();
                emit(kTarget, {x, location - FRAG_RESULT_DATA0, nir_intrinsic_component(in) + c});
                if (asFloat) setFloat(d, c, x);
                else setBits(d, c, narrowed(x, d->bit_size));
            }
            return;
        }

        case nir_intrinsic_load_vertex_id: facts->vertexId = true; return systems(d, kSysVertexId);
        case nir_intrinsic_load_instance_id: facts->instanceId = true; return systems(d, kSysInstanceId);
        case nir_intrinsic_load_base_vertex: return systems(d, kSysBaseVertex);
        case nir_intrinsic_load_first_vertex: return systems(d, kSysFirstVertex);
        case nir_intrinsic_load_base_instance: return systems(d, kSysBaseInstance);
        case nir_intrinsic_load_draw_id: return systems(d, kSysDrawId);
        case nir_intrinsic_load_frag_coord: facts->fragCoord = true; return systems(d, kSysFragX);
        case nir_intrinsic_load_front_face: facts->frontFace = true; return systems(d, kSysFrontFace);
        case nir_intrinsic_load_point_coord: return systems(d, kSysPointX);
        case nir_intrinsic_load_primitive_id: facts->primitiveId = true; return systems(d, kSysPrimitiveId);
        case nir_intrinsic_load_sample_id: flags |= kPerSample; return systems(d, kSysSampleId);
        case nir_intrinsic_load_sample_mask_in: return systems(d, kSysSampleMaskIn);
        case nir_intrinsic_load_layer_id: return systems(d, kSysLayer);
        case nir_intrinsic_load_helper_invocation: case nir_intrinsic_is_helper_invocation: return systems(d, kSysHelper);
        case nir_intrinsic_load_local_invocation_id: return systems(d, kSysLocalX);
        case nir_intrinsic_load_local_invocation_index: return systems(d, kSysLocalIndex);
        case nir_intrinsic_load_workgroup_id: return systems(d, kSysGroupX);
        case nir_intrinsic_load_num_workgroups: return systems(d, kSysGroupsX);
        case nir_intrinsic_load_workgroup_size: return systems(d, kSysSizeX);
        case nir_intrinsic_load_subgroup_id: return systems(d, kSysSubgroupId);
        case nir_intrinsic_load_num_subgroups: return systems(d, kSysNumSubgroups);
        case nir_intrinsic_load_subgroup_invocation: return systems(d, kSysLane);
        case nir_intrinsic_load_subgroup_size: return setBits(d, 0, constant(kLanes));
        case nir_intrinsic_load_global_invocation_id:
            for (uint32_t c = 0; c < d->num_components; c++) {
                if (needs[indexOf(d, c)] == 0) continue;
                const uint32_t v = binary(kIadd, binary(kImul, system(kSysGroupX + c), system(kSysSizeX + c)), system(kSysLocalX + c));
                setBits(d, c, narrowed(v, d->bit_size));
            }
            return;

        case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
        case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse: {
            const bool x = in->intrinsic == nir_intrinsic_ddx || in->intrinsic == nir_intrinsic_ddx_fine || in->intrinsic == nir_intrinsic_ddx_coarse;
            for (uint32_t c = 0; c < d->num_components; c++) setFloat(d, c, unary(x ? kDdx : kDdy, flt(in->src[0], c)));
            return;
        }
        case nir_intrinsic_demote: case nir_intrinsic_terminate: flags |= kHasKill; emit(kKill, {}); return;
        case nir_intrinsic_demote_if: case nir_intrinsic_terminate_if: flags |= kHasKill; emit(kKillIf, {bits(in->src[0])}); return;
        case nir_intrinsic_barrier:
            if (nir_intrinsic_execution_scope(in) >= SCOPE_WORKGROUP && nir->info.stage == MESA_SHADER_COMPUTE) {
                flags |= kHasBarrier;
                emit(kBarrier, {});
            }
            return;

        case nir_intrinsic_vote_any: return lanes(kVoteAny);
        case nir_intrinsic_vote_all: return lanes(kVoteAll);
        case nir_intrinsic_ballot:
            setBits(d, 0, unary(kBallot, bits(in->src[0])));
            for (uint32_t c = 1; c < d->num_components; c++) setBits(d, c, constant(0));
            return;
        case nir_intrinsic_elect: {
            const uint32_t x = fresh();
            emit(kElect, {x});
            return setBits(d, 0, x);
        }
        case nir_intrinsic_read_first_invocation: return lanes(kReadFirst);
        case nir_intrinsic_read_invocation: case nir_intrinsic_shuffle:
            for (uint32_t c = 0; c < d->num_components; c++) setBits(d, c, binary(kShuffle, bits(in->src[0], c), bits(in->src[1])));
            return;
        case nir_intrinsic_shuffle_xor: case nir_intrinsic_shuffle_up: case nir_intrinsic_shuffle_down: {
            const Op op = in->intrinsic == nir_intrinsic_shuffle_xor ? kIxor : in->intrinsic == nir_intrinsic_shuffle_up ? kIsub : kIadd;
            const uint32_t from = binary(op, system(kSysLane), bits(in->src[1]));
            for (uint32_t c = 0; c < d->num_components; c++) setBits(d, c, binary(kShuffle, bits(in->src[0], c), from));
            return;
        }
        case nir_intrinsic_quad_broadcast: {
            const uint32_t from = binary(kIor, withNumber(kIandI, system(kSysLane), ~3u), withNumber(kIandI, bits(in->src[1]), 3));
            for (uint32_t c = 0; c < d->num_components; c++) setBits(d, c, binary(kShuffle, bits(in->src[0], c), from));
            return;
        }
        case nir_intrinsic_quad_swap_horizontal: case nir_intrinsic_quad_swap_vertical: case nir_intrinsic_quad_swap_diagonal: {
            const uint32_t by = in->intrinsic == nir_intrinsic_quad_swap_horizontal ? 1 : in->intrinsic == nir_intrinsic_quad_swap_vertical ? 2 : 3;
            const uint32_t from = binary(kIxor, system(kSysLane), constant(by));
            for (uint32_t c = 0; c < d->num_components; c++) setBits(d, c, binary(kShuffle, bits(in->src[0], c), from));
            return;
        }
        case nir_intrinsic_reduce: case nir_intrinsic_inclusive_scan: case nir_intrinsic_exclusive_scan: {
            const nir_op op = nir_op(nir_intrinsic_reduction_op(in));
            uint32_t how;
            if (!reductionOf(op, &how) || d->bit_size == 64) {
                no("this reduction");
                return;
            }
            const uint32_t kind = in->intrinsic == nir_intrinsic_reduce ? kReduceAll : in->intrinsic == nir_intrinsic_inclusive_scan ? kScanInclusive : kScanExclusive;
            const uint32_t cluster = in->intrinsic == nir_intrinsic_reduce ? nir_intrinsic_cluster_size(in) : 0;
            const bool f = isFloat(nir_op_infos[op].input_types[0]);
            for (uint32_t c = 0; c < d->num_components; c++) {
                const uint32_t x = fresh();
                emit(kReduce, {x, f ? flt(in->src[0], c) : bits(in->src[0], c), kind, how, cluster});
                if (f) setFloat(d, c, x);
                else setBits(d, c, d->bit_size == 1 ? x : narrowed(x, d->bit_size));
            }
            return;
        }
        default: no(std::string("the intrinsic ") + nir_intrinsic_infos[in->intrinsic].name); return;
        }
    }

    std::unordered_map<uint32_t, std::vector<Value>> registers;   // by the declaration's index

    void block(nir_block* b) {
        nir_foreach_instr(instr, b) {
            if (!ok) return;
            const nir_def* d = nir_instr_def(instr);
            at = &main;
            if (d != nullptr && isUniform(instr)) {
                uniform[d->index] = 1;
                at = &before;
            }
            switch (instr->type) {
            case nir_instr_type_alu: alu(nir_instr_as_alu(instr)); break;
            case nir_instr_type_tex: texture(nir_instr_as_tex(instr)); break;
            case nir_instr_type_intrinsic: intrinsic(nir_instr_as_intrinsic(instr)); break;
            case nir_instr_type_load_const: break;   // (made where it is used)
            case nir_instr_type_undef:
                for (uint32_t c = 0; c < d->num_components; c++) {
                    of(d, c) = Value{constant(0), constant(0), constant(0)};
                }
                break;
            case nir_instr_type_jump: {
                const nir_jump_type j = nir_instr_as_jump(instr)->type;
                if (j == nir_jump_break) emit(kBreak, {});
                else if (j == nir_jump_continue) emit(kContinue, {});
                else no("a return from within");
                break;
            }
            default: no("an instruction of type " + std::to_string(int(instr->type))); break;
            }
        }
        at = &main;
    }

    void list(struct exec_list* nodes) {
        foreach_list_typed(nir_cf_node, node, node, nodes) {
            if (!ok) return;
            if (node->type == nir_cf_node_block) {
                block(nir_cf_node_as_block(node));
            } else if (node->type == nir_cf_node_if) {
                nir_if* f = nir_cf_node_as_if(node);
                const uint32_t c = bits(f->condition);
                const bool other = !(nir_cf_list_is_empty_block(&f->else_list));
                const uint32_t start = emit(kIf, {c, 0});
                list(&f->then_list);
                uint32_t middle = 0;
                if (other) {
                    middle = emit(kElse, {0});
                    main[start + 2] = middle;
                    list(&f->else_list);
                }
                const uint32_t end = emit(kEndIf, {0});
                main[end + 1] = end;
                main[(other ? middle + 1 : start + 2)] = end;
            } else if (node->type == nir_cf_node_loop) {
                nir_loop* l = nir_cf_node_as_loop(node);
                if (nir_loop_has_continue_construct(l)) {
                    no("a loop's continue construct");
                    return;
                }
                emit(kLoop, {});
                const uint32_t body = uint32_t(main.size());
                list(&l->body);
                emit(kEndLoop, {body});
            }
        }
    }

    void run() {
        nir_index_ssa_defs(impl);
        first.assign(impl->ssa_alloc, 0);
        uniform.assign(impl->ssa_alloc, 0);
        uint32_t n = 0;
        nir_foreach_block(b, impl) {
            nir_foreach_instr(instr, b) {
                const nir_def* d = nir_instr_def(instr);
                if (d == nullptr) continue;
                first[d->index] = n;
                n += d->num_components;
            }
        }
        value.assign(n, Value{});
        needs.assign(n, 0);
        findNeeds();
        nir_foreach_reg_decl(decl, impl) {
            if (nir_intrinsic_num_array_elems(decl) != 0) {
                no("an indexed register");
                return;
            }
            std::vector<Value>& r = registers[decl->def.index];
            r.resize(nir_intrinsic_num_components(decl));
            for (Value& v : r) {
                v.bits = fresh();
                if (nir_intrinsic_bit_size(decl) == 64) v.high = fresh();
            }
        }
        list(&impl->body);
        at = &main;
        emit(kEnd, {});
        at = &before;
        emit(kEnd, {});
        at = &main;
    }
};

// --- slots ------------------------------------------------------------------------------------------------------------------

// each value of CODE (before[0, SPLIT), main after it) a slot: from where it is first written to where it is last read,
// and through the whole of a loop it lives across; a value main takes from the part before stays to the end, that part
// being run once for many batches. A result never shares a slot with what it is made of: the interpreter writes some
// results before it has read everything.
uint32_t assignSlots(std::vector<uint32_t>& code, uint32_t split, uint32_t values) {
    struct Life {
        uint32_t from = ~0u, to = 0;
        uint32_t writes = 0;
    };
    std::vector<Life> life(values);
    struct Span {
        uint32_t from, to;
    };
    std::vector<Span> loops;
    std::vector<uint32_t> open;
    for (uint32_t at = 0; at < code.size(); at += code[at] >> 16) {
        const uint32_t op = code[at] & 0xffff;
        if (op == kLoop) open.push_back(at);
        if (op == kEndLoop) {
            loops.push_back({open.back(), at});   // (inner ones first)
            open.pop_back();
        }
        const char* s = opSignature(op);
        for (uint32_t i = 0; s[i] != 0; i++) {
            const uint32_t v = code[at + 1 + i];
            if ((s[i] != 'd' && s[i] != 's' && s[i] != 'o' && s[i] != 'e') || v == kNoSlot) continue;
            Life& l = life[v];
            l.from = std::min(l.from, at);
            l.to = std::max(l.to, at);
            if (op == kMerge && i == 0) l.writes = 2;
        }
    }
    for (Life& l : life) {
        if (l.from == ~0u) continue;
        if (l.from < split && l.to >= split) l.to = uint32_t(code.size());
        for (const Span& s : loops) {
            const bool starts = l.from >= s.from && l.from <= s.to, ends = l.to >= s.from && l.to <= s.to;
            if (!starts && !ends) continue;
            if (starts && ends && l.writes < 2) continue;   // one turn's own
            if (starts) l.from = s.from;
            if (l.from <= s.from) l.to = std::max(l.to, s.to);
        }
    }
    std::vector<uint32_t> order;
    for (uint32_t v = 0; v < values; v++) {
        if (life[v].from != ~0u) order.push_back(v);
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return life[a].from != life[b].from ? life[a].from < life[b].from : a < b; });
    std::vector<uint32_t> slot(values, 0), spare;
    std::vector<std::pair<uint32_t, uint32_t>> busy;   // by where they end, a heap with the nearest on top
    auto later = [](const std::pair<uint32_t, uint32_t>& a, const std::pair<uint32_t, uint32_t>& b) { return a.first > b.first; };
    uint32_t slots = 0;
    for (uint32_t v : order) {
        while (!busy.empty() && busy.front().first < life[v].from) {
            spare.push_back(busy.front().second);
            std::pop_heap(busy.begin(), busy.end(), later);
            busy.pop_back();
        }
        if (spare.empty()) {
            slot[v] = slots++;
        } else {
            slot[v] = spare.back();
            spare.pop_back();
        }
        busy.push_back({life[v].to, slot[v]});
        std::push_heap(busy.begin(), busy.end(), later);
    }
    for (uint32_t at = 0; at < code.size(); at += code[at] >> 16) {
        const char* s = opSignature(code[at] & 0xffff);
        for (uint32_t i = 0; s[i] != 0; i++) {
            uint32_t& v = code[at + 1 + i];
            if ((s[i] == 'd' || s[i] == 's' || s[i] == 'o' || s[i] == 'e') && v != kNoSlot) v = slot[v];
        }
    }
    return std::max(slots, 1u);
}

bool compileNir(nir_shader* nir, uint32_t samples, std::vector<uint32_t>* words, Facts* facts, std::string* why) {
    const std::string name = nir->info.name ? nir->info.name : "the function";
    const bool compute = nir->info.stage == MESA_SHADER_COMPUTE || nir->info.stage == MESA_SHADER_KERNEL;
    if (!compute && nir->info.stage != MESA_SHADER_VERTEX && nir->info.stage != MESA_SHADER_FRAGMENT) {
        return refuse(why, name + " is a post-tessellation stage: not served on the processor");
    }
    nir_function_impl* impl = nir_shader_get_entrypoint(nir);
    if (impl == nullptr) return refuse(why, name + " has no body");
    const nir_variable_mode io = nir_variable_mode(nir_var_shader_in | nir_var_shader_out);

    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_lower_system_values);
    nir_lower_compute_system_values_options sysvals{};
    NIR_PASS(_, nir, nir_lower_compute_system_values, &sysvals);
    NIR_PASS(_, nir, nir_lower_io_to_temporaries, impl, true, false);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_frexp);
    NIR_PASS(_, nir, nir_lower_io, io, vec4Size, nir_lower_io_use_interpolated_input_intrinsics);
    if (nir->scratch_size != 0 && nir->scratch_size <= 1024) {
        NIR_PASS(_, nir, nir_lower_scratch_to_var);
        NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    }
    if (compute) {
        NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared, sharedLayout);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    }
    nir_lower_tex_options tex{};
    tex.lower_txp = ~0u;
    tex.lower_tg4_offsets = true;
    tex.lower_invalid_implicit_lod = true;
    NIR_PASS(_, nir, nir_lower_tex, &tex);
    optimize(nir);
    // what is still an array indexed at run time, in private memory
    NIR_PASS(_, nir, nir_lower_vars_to_scratch, nir_var_function_temp, 0, scratchLayout, scratchLayout);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_function_temp, nir_address_format_32bit_offset);
    nir_lower_subgroups_options groups{};
    groups.subgroup_size = kLanes;
    groups.ballot_bit_size = 32;
    groups.ballot_components = 1;
    groups.lower_to_scalar = true;
    groups.lower_vote_eq = true;
    groups.lower_vote_bool_eq = true;
    groups.lower_subgroup_masks = true;
    groups.lower_inverse_ballot = true;
    groups.lower_rotate_to_shuffle = true;
    groups.lower_rotate_clustered_to_shuffle = true;
    groups.lower_quad_vote = true;
    groups.lower_boolean_reduce = true;
    NIR_PASS(_, nir, nir_lower_subgroups, &groups);
    NIR_PASS(_, nir, nir_lower_pack);
    NIR_PASS(_, nir, nir_lower_bit_size, intBits, nullptr);
    NIR_PASS(_, nir, nir_lower_int64);
    optimize(nir);
    bool more;
    uint32_t turns = 0;
    do {
        more = false;
        NIR_PASS(more, nir, nir_opt_algebraic_late);
        NIR_PASS(_, nir, nir_opt_constant_folding);
        NIR_PASS(_, nir, nir_copy_prop);
        NIR_PASS(_, nir, nir_opt_dce);
        NIR_PASS(_, nir, nir_opt_cse);
    } while (more && ++turns < 20);
    NIR_PASS(_, nir, nir_lower_bit_size, intBits, nullptr);
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_lower_phis_to_scalar, true);
    NIR_PASS(_, nir, nir_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    const nir_move_options moves = nir_move_options(nir_move_const_undef | nir_move_comparisons | nir_move_copies | nir_move_load_ubo);
    // (nir_opt_sink looks for the nearest block over two others, and never ends when control does not reach one of them)
    if (everyBlockReached(nir_shader_get_entrypoint(nir))) NIR_PASS(_, nir, nir_opt_sink, moves);
    constantsFirst(nir);
    NIR_PASS(_, nir, nir_convert_to_lcssa, false, false);
    NIR_PASS(_, nir, nir_convert_from_ssa, true, false);
    NIR_PASS(_, nir, nir_opt_dce);

    *facts = Facts{};
    Selector s{};
    s.nir = nir;
    s.impl = nir_shader_get_entrypoint(nir);
    s.facts = facts;
    s.why = why;
    s.samples = samples;
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        if (nir->info.fs.early_fragment_tests) s.flags |= kEarlyTests;
        if (nir->info.fs.uses_sample_shading) s.flags |= kPerSample;
    }
    s.run();
    if (!s.ok) return false;
    if ((s.flags & kReadsTarget) && samples > 1) s.flags |= kPerSample;

    const uint32_t split = uint32_t(s.before.size());
    std::vector<uint32_t> code = std::move(s.before);
    code.insert(code.end(), s.main.begin(), s.main.end());
    ProgramHeader h{};
    h.slots = assignSlots(code, split, s.values);
    // the jumps counted from the program's own start
    for (uint32_t at = split; at < code.size(); at += code[at] >> 16) {
        const char* g = opSignature(code[at] & 0xffff);
        for (uint32_t i = 0; g[i] != 0; i++) {
            if (g[i] == 'j') code[at + 1 + i] += split + kHeaderWords;
        }
    }
    h.magic = kMagic;
    h.version = kVersion;
    h.mainAt = kHeaderWords + split;
    h.constantAt = kHeaderWords + uint32_t(code.size());
    h.constantBytes = nir->constant_data_size;
    h.words = h.constantAt + (h.constantBytes + 3) / 4;
    h.scratchBytes = (nir->scratch_size + 15) & ~15u;
    h.flags = s.flags;
    h.instructions = s.instructions;
    words->assign(h.words, 0);
    memcpy(words->data(), &h, sizeof h);
    memcpy(words->data() + kHeaderWords, code.data(), 4 * code.size());
    if (h.constantBytes != 0) memcpy(words->data() + h.constantAt, nir->constant_data, h.constantBytes);
    facts->sharedBytes = nir->info.shared_size;
    for (uint32_t k = 0; k < 3; k++) facts->localSize[k] = nir->info.workgroup_size[k];
    facts->localSizeVariable = nir->info.workgroup_size_variable;
    std::string bad;
    if (!verify(words->data(), words->size(), &bad)) return refuse(why, name + ": " + bad);
    return true;
}

// what is made of a Translation's NIR
struct Made {
    std::vector<uint32_t> words;
    Facts facts;
    uint32_t ubos = 0, ssbos = 0, images = 0;
};

class Processor final : public Backend {
    const nir_shader_compiler_options* options(std::string*) override {
        // (the GLSL types the passes ask for, for this thread's life)
        struct Types {
            Types() { glsl_type_singleton_init_or_ref(); }
            ~Types() { glsl_type_singleton_decref(); }
        };
        thread_local Types types;
        (void)types;
        return nirOptions();
    }
    bool compile(Translation& t, bool, std::string* why) override {
        auto m = std::make_shared<Made>();
        t.made = m;
        m->ubos = t.nir->info.num_ubos, m->ssbos = t.nir->info.num_ssbos, m->images = t.nir->info.num_images;
        return compileNir(t.nir, t.fbSamples, &m->words, &m->facts, why);
    }
    bool fillKernel(Translation& t, const KernelHome& out, uint32_t highestSampler, std::string* why) override {
        Made& m = *static_cast<Made*>(t.made.get());
        Kernel& k = out.k;
        if (!declareResources(t, out, why)) return false;
        out.words = std::move(m.words);
        if (listingsWanted()) out.listing = listing(out.words.data(), out.words.size());
        k.words = out.words.data();
        k.numWords = uint32_t(out.words.size());
        k.instrlen = k.numWords / 32;   // (a count of 128 bytes, which the cache's reader holds to the words there are)
        k.maxReg = k.maxHalfReg = -1;
        k.sharedSize = m.facts.sharedBytes;
        for (uint32_t i = 0; i < 3; i++) k.localSize[i] = m.facts.localSize[i];
        k.localSizeVariable = m.facts.localSizeVariable;
        k.localIdRegid = k.workGroupIdRegid = kNoRegid;
        k.driverParamsOffsetVec4 = -1;
        k.numUbos = m.ubos;
        k.numSsbos = m.ssbos;
        markUndeclared(t, k);
        k.numIbos = m.ssbos + m.images;
        k.numSamp = std::max(k.numTextureSlots, k.samplerMask != 0 ? highestSampler + 1 : 0u);
        for (uint32_t i = 0; i < kMaxBufs; i++) k.bufs[i] = KernelBuf{0, kNoConstRegid};
        k.numwgConstRegid = kNoConstRegid;
        k.name = out.name.c_str();
        k.source = "";
        return secondWay() == nullptr || compileAgain(t, out, why);
    }
    bool compileAgain(Translation& t, const KernelHome& out, std::string* why) {
        std::string refused;
        nir_shader* nir = secondWay()(t.nir->info.stage, out.k, options(why), &refused);
        if (nir == nullptr) return refuse(why, refused);
        ralloc_steal(t.mem, nir);
        std::vector<uint32_t> words;
        Facts facts;
        if (!compileNir(nir, t.fbSamples, &words, &facts, why)) return false;
        out.words = std::move(words);
        if (listingsWanted()) out.listing = listing(out.words.data(), out.words.size());
        out.k.words = out.words.data();
        out.k.numWords = uint32_t(out.words.size());
        out.k.instrlen = out.k.numWords / 32;
        return true;
    }
    // the tables the link and the draw's checks read. There are no registers: a number stands where one is written
    bool fillStage(Translation& t, const OutputClasses& oc, Stage& s, std::string* why) override {
        const Facts& f = static_cast<Made*>(t.made.get())->facts;
        const bool vs = t.nir->info.stage == MESA_SHADER_VERTEX;
        constexpr uint32_t none = a6xx::kRegidNone;
        s.kind = vs ? kStageVertex : kStageFragment;
        s.numInputs = s.numOutputs = s.numAttributes = s.totalIn = 0;
        s.positionRegid = s.pointSizeRegid = s.vertexIdRegid = s.instanceIdRegid = none;
        s.fragCoordRegid = s.faceRegid = s.sampleIdRegid = s.sampleMaskInRegid = none;
        s.depthRegid = s.sampleMaskRegid = s.stencilRefRegid = none;
        for (uint32_t i = 0; i < kIjCount; i++) s.ijRegid[i] = none;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) s.colorRegid[i] = none, s.colorHalf[i] = 0;
        bool full = false;
        auto input = [&](uint32_t slot, uint32_t mask, bool bary, bool flat) {
            if (s.numInputs == kMaxStageInputs) {
                full = true;
                return;
            }
            StageInput& in = s.inputs[s.numInputs];
            in = StageInput{uint8_t(slot), uint8_t(4 * s.numInputs), uint8_t(mask), 0, 0, uint8_t(bary), uint8_t(flat), 0};
            if (bary) in.inloc = uint8_t(s.totalIn), s.totalIn += uint32_t(util_last_bit(mask));
            s.numInputs++;
        };
        auto output = [&](uint32_t slot) -> uint32_t {
            if (s.numOutputs == kMaxStageOutputs) {
                full = true;
                return none;
            }
            const uint8_t regid = uint8_t(4 * s.numOutputs);
            s.outputs[s.numOutputs++] = StageOutput{uint8_t(slot), regid, 0, uint8_t(slot < kOutputLocations && oc.known[slot] ? oc.cls[slot] : 0)};
            return regid;
        };
        if (vs) {
            for (uint32_t a = 0; a < kMaxVertexAttributes; a++) {
                if (f.attributes >> a & 1) input(VERT_ATTRIB_GENERIC0 + a, 0xf, false, false), s.numAttributes++;
            }
            if (f.vertexId) s.vertexIdRegid = 0;
            if (f.instanceId) s.instanceIdRegid = 0;
            if (f.position) s.positionRegid = output(VARYING_SLOT_POS);
            if (f.pointSize) s.pointSizeRegid = output(VARYING_SLOT_PSIZ);
            for (uint32_t n = 0; n < kMaxVaryings; n++) {
                if (f.varyings[n] != 0) output(VARYING_SLOT_VAR0 + n);
            }
            s.writesLayer = f.layer, s.writesViewport = f.viewport, s.clipMask = f.clip;
        } else {
            for (uint32_t n = 0; n < kMaxVaryings; n++) {
                if (f.varyings[n] != 0) input(VARYING_SLOT_VAR0 + n, f.varyings[n], true, f.flat >> n & 1);
            }
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (f.colors[i] != 0) s.colorRegid[i] = output(FRAG_RESULT_DATA0 + i), s.numColorOutputs = i + 1;
            }
            if (f.depth) s.depthRegid = output(FRAG_RESULT_DEPTH);
            if (f.stencil) s.stencilRefRegid = output(FRAG_RESULT_STENCIL);
            if (f.sampleMask) s.sampleMaskRegid = output(FRAG_RESULT_SAMPLE_MASK);
            if (f.fragCoord) s.fragCoordRegid = 0, s.fragcoordCompmask = 0xf;
            if (f.frontFace) s.faceRegid = 0;
            const uint32_t flags = reinterpret_cast<const ProgramHeader*>(s.k.words)->flags;
            s.writesPos = f.depth, s.writesSmask = f.sampleMask, s.writesStencilref = f.stencil, s.dualSrcBlend = f.dualSource;
            s.hasKill = (flags & kHasKill) != 0, s.perSamp = (flags & kPerSample) != 0, s.fbRead = (flags & kReadsTarget) != 0;
            s.readsPrimid = f.primitiveId;
            s.earlyTests = (flags & kEarlyTests) != 0;
        }
        return !full || refuse(why, std::string(t.name()) + " has more inputs or outputs than a Stage holds");
    }
    bool oneBufferTable() const override { return false; }
    bool thrifty(bool) override { return false; }
    bool linked(const Stage&, const Stage&, const Linkage&, std::string*) override { return true; }
};

}  // namespace

SecondWay& secondWay() {
    static SecondWay way = nullptr;
    return way;
}

}  // namespace arcturus::engine::cpu

namespace arcturus::engine {
Backend* processorBackend() {
    static cpu::Processor* p = new cpu::Processor;
    return p;
}
}  // namespace arcturus::engine
#endif

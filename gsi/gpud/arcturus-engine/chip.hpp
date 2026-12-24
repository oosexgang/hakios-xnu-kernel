// SPDX-License-Identifier: MIT
// Which Adreno a chip id is: Mesa's table of them, for darwin-gpud alone (kgsl.cpp), which asks it whether Arcturus
// Engine drives the phone's before it takes the GPU for it.
//
// The rows are Mesa's src/freedreno/common/freedreno_devices.py, one per chip family (NOTICE.md: Mesa, MIT), as the
// hakios-gsi project's tools/chips.py wrote them out; the fields keep Mesa's names. The engine there reads all of a row;
// here the id, the name and the generation are what is asked. The names are in a namespace of the engine's, and the
// directory is named as its headers', so that the table can move there when its command streams read it.
#pragma once

#include <cstdint>

namespace arcturus::engine {

// one register Mesa writes at every batch start, with its value (freedreno_devices.py's raw_magic_regs)
struct ChipMagicRaw {
    uint32_t reg, value;
};

// The fields of Mesa's struct fd_dev_info an engine for them all reads (freedreno_dev_info.h), with Mesa's names: the top level
// and the a6xx part flattened into one. The order is tools/chips.py's.
struct ChipInfo {
    uint32_t chip;   // the generation: 3 A3XX ... 8 A8XX
    uint32_t tile_align_w, tile_align_h, gmem_align_w, gmem_align_h, tile_max_w, tile_max_h, num_vsc_pipes, cs_shared_mem_size,
        wave_granularity, fibers_per_sp, threadsize_base, max_waves, highest_bank_bit, ubwc_swizzle, macrotile_mode, compute_lb_size,
        num_ccu;   // (Mesa's union with num_sp_cores: "number of CCU is always equal to the number of SP")
    uint32_t reg_size_vec4, instr_cache_size, sysmem_per_ccu_depth_cache_size, sysmem_per_ccu_color_cache_size,
        gmem_ccu_color_cache_fraction, prim_alloc_threshold, vs_max_inputs_count;
    bool has_lpac, supports_double_threadsize, has_gmem_fast_clear, concurrent_resolve, has_early_preamble, has_lrz_feedback,
        has_legacy_pipeline_shading_rate, has_cp_reg_write, has_8bpp_ubwc, broken_ds_ubwc_quirk, has_ubwc_linear_mipmap_fallback,
        has_tex_filter_cubic, has_z24uint_s8uint, has_fs_tex_prefetch, has_sampler_minmax, indirect_draw_wfm_quirk, has_hw_multiview;
    // what the blob writes to these at every batch start; Mesa does not know what most of the bits mean either
    struct {
        uint32_t PC_POWER_CNTL, TPL1_DBG_ECO_CNTL, GRAS_DBG_ECO_CNTL, SP_CHICKEN_BITS, UCHE_CLIENT_PF, PC_MODE_CNTL, SP_DBG_ECO_CNTL,
            RB_DBG_ECO_CNTL, RB_DBG_ECO_CNTL_blit, HLSQ_DBG_ECO_CNTL, RB_UNKNOWN_8E01, VPC_DBG_ECO_CNTL, UCHE_UNKNOWN_0E12;
    } magic;
    const ChipMagicRaw* magic_raw;
    uint32_t magic_raw_count;
};

// one of Mesa's chip ids (fd_dev_recs[]): the id, the name Mesa gives it, its ChipInfo (an index into kChipInfos)
struct ChipRow {
    uint32_t gpu_id;
    uint64_t chip_id;
    const char* name;
    uint32_t info;
};

#include "arcturus-engine/chip_table.inc"

// How far Arcturus Engine as it is in this tree (graphics/arcturus) has gone with a chip: kVerified, the chip it is
// written for and measured on (the A635 family: the phone's Adreno 642L, chip id 0x06030500); kExperimental, the rest of
// the A6XX generation, whose rows differ from it in values and not in the registers, but whose values the engine here
// does not read from a table yet: it writes the A635's; kUnsupported, every other generation.
enum class ChipSupport : uint8_t { kUnsupported, kExperimental, kVerified };
inline constexpr uint64_t kVerifiedChipId = 0x06030500;

// Mesa's row for CHIP_ID, as freedreno_dev_info.c's dev_id_compare finds it for an id without a gpu_id (what kgsl and
// the kernel give, and what the compiler is created with): an exact match, or a row whose patch byte is 0xff and whose
// core, major and minor are the id's, or either of the two once the id's fuse bits (47..32) are taken as the row's
// wildcard 0xffff; the first row in Mesa's order. The kernel gives the id with the speed bin in the fuse bits, as
// msm's CHIP_ID does, which names the part where Mesa has a row for it ("Adreno 7c+ Gen 3" for the phone's 0x75);
// an id no row has with them is looked up without them, as turnip on kgsl, whose chip id has none, finds it (the
// FD644's row, 0x06060201, has no wildcard). nullptr: no row of the A3XX to A7XX generations (Mesa has none for the
// A308 or the A418).
constexpr const ChipRow* chipRow(uint64_t chipId) {
    if (chipId == 0) return nullptr;
    constexpr uint64_t kFuseWildcard = 0x0000ffff00000000ull;
    for (const ChipRow& r : kChipRows) {
        if (r.chip_id == chipId) return &r;
        if ((r.chip_id & 0xff) == 0xff && (r.chip_id & 0xffffff00u) == (chipId & 0xffffff00u)) return &r;
        if ((r.chip_id & kFuseWildcard) == kFuseWildcard) {
            const uint64_t any = chipId | kFuseWildcard;
            if (r.chip_id == any) return &r;
            if ((r.chip_id & 0xff) == 0xff && (r.chip_id & 0xffffff00u) == (any & 0xffffff00u)) return &r;
        }
    }
    return (chipId >> 32) != 0 ? chipRow(chipId & 0xffffffffu) : nullptr;
}

constexpr ChipSupport chipSupport(const ChipRow* row) {
    const ChipRow* verified = chipRow(kVerifiedChipId);
    if (row == nullptr) return ChipSupport::kUnsupported;
    if (row->info == verified->info) return ChipSupport::kVerified;
    return kChipInfos[row->info].chip == 6 ? ChipSupport::kExperimental : ChipSupport::kUnsupported;
}

constexpr const char* chipSupportName(ChipSupport s) {
    return s == ChipSupport::kVerified ? "verified" : s == ChipSupport::kExperimental ? "experimental" : "unsupported";
}

}  // namespace arcturus::engine

// A dispatch's packets (dispatch_packets.hpp), in the order of Mesa's computerator (compute.hpp's file comment).
//
// SPDX-License-Identifier: MIT
#include "adreno/dispatch_packets.hpp"

#include "adreno/a6xx.hpp"
#include "adreno/packets.hpp"
#include "core/compute.hpp"

namespace arcturus::engine::dispatch_packets {

using namespace a6xx;
using namespace packets;
using namespace shader_packets;

// (the program, its constants and its buffers go to one block, its textures and samplers to SB6_CS_TEX, where ST6_SHADER is
// sampler descriptors of 16 bytes and ST6_CONSTANTS texture descriptors of 64: fd6_texture.cc:593-687 is the only reading
// of that double meaning)
static constexpr Stage kCompute = {CP_LOAD_STATE6_FRAG, SB6_CS_SHADER, REG_A6XX_SP_CS_CTRL_REG0, REG_A6XX_SP_CS_INSTRLEN, REG_A6XX_SP_CS_OBJ_FIRST_EXEC_OFFSET,
                                   REG_A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET};
static constexpr uint32_t kDimensions = 3;

void writeCpp(pm4::Stream& stream, const Dispatch& d) {
    auto is = [&](Dispatch::Is bit) { return (d.is & bit) != 0; };
    const Shader& k = d.kernel;
    const a6xx_threadsize threads = k.is & Shader::kDoubled ? THREAD128 : THREAD64;
    if (is(Dispatch::kPrelude)) {
        reg(stream, REG_A6XX_SP_MODE_CONTROL, A6XX_SP_MODE_CONTROL_CONSTANT_DEMOTION_ENABLE | A6XX_SP_MODE_CONTROL_ISAMMODE(ISAMMODE_GL));
        reg(stream, REG_A6XX_SP_PERFCTR_ENABLE, A6XX_SP_PERFCTR_ENABLE_CS);
        reg(stream, REG_A6XX_SP_FLOAT_CNTL, 0);
    }
    if (is(Dispatch::kTextureMode)) {
        // the TP's own copy of ISAMMODE (isaml's coordinate convention depends on it, and SP_MODE_CONTROL's copy above is
        // not it: Gallium writes both, fd6_emit.cc:977-981), and the border colour table both TP base registers read for
        // a CLAMP_TO_BORDER sampler (fd6_emit.cc:1035-1038): entry 0 of it, zeros, is in the dispatch's own table
        reg(stream, REG_A6XX_SP_TP_MODE_CNTL, spTpModeCntl());
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, d.table + compute::kTableBorderColorAt);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, d.table + compute::kTableBorderColorAt);
    }
    if (is(Dispatch::kDropsLoads)) {
        // whatever state loads are still queued for any stage are dropped before the new program's
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD,
            A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_CS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_CS_IBO | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
    }
    reg(stream, REG_A6XX_HLSQ_CS_CNTL, hlsqCsCntl(k.constants));
    {
        uint32_t v[2] = {spCsConfig(k.buffers, k.samplers, d.samplerStates), k.instructions};   // SP_CS_CONFIG, SP_CS_INSTRLEN
        stream.registers(REG_A6XX_SP_CS_CONFIG, v, 2);
    }
    reg(stream, REG_A6XX_SP_CS_CTRL_REG0,
        spCsCtrlReg0(k.full, k.half, k.branches, threads, (k.is & Shader::kMerged) != 0, (k.is & Shader::kEarlyPreamble) != 0));
    // the shared memory and constant split, in both the SP's and (gen4's) the HLSQ's copy, the same value: Gallium gives
    // the HLSQ the real size where computerator writes 1, and the one that is right when they disagree is not measured
    uint32_t ctrl1 = spCsCtrlReg1(d.shared, k.constants);
    reg(stream, REG_A6XX_SP_CS_CTRL_REG1, ctrl1);
    if (is(Dispatch::kCopies)) {
        reg(stream, REG_A6XX_HLSQ_CS_CTRL_REG1, ctrl1);
    }
    {
        uint32_t v[2] = {csCntl0(d.groupId, d.localId), csCntl1(threads)};
        stream.registers(REG_A6XX_HLSQ_CS_CNTL_0, v, 2);   // HLSQ_CS_CNTL_0, HLSQ_CS_CNTL_1
        if (is(Dispatch::kCopies)) {
            stream.registers(REG_A6XX_SP_CS_CNTL_0, v, 2); // SP_CS_CNTL_0, SP_CS_CNTL_1 (has_lpac)
        }
    }
    {
        uint32_t v[3] = {0, uint32_t(k.code), uint32_t(k.code >> 32)};   // SP_CS_OBJ_FIRST_EXEC_OFFSET, SP_CS_OBJ_START lo, hi
        stream.registers(REG_A6XX_SP_CS_OBJ_FIRST_EXEC_OFFSET, v, 3);
    }
    if (k.privateAt != 0) {
        // SP_CS_PVT_MEM_PARAM, _ADDR lo, hi, _SIZE and the stack offset as tu6_emit_xs writes a stage's (the draw's the same)
        uint32_t v[4] = {A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(k.privatePerFiber), uint32_t(k.privateAt), uint32_t(k.privateAt >> 32),
                         A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(k.privatePerSp) | (k.privatePerWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)};
        stream.registers(REG_A6XX_SP_CS_PVT_MEM_PARAM, v, 4);
        reg(stream, REG_A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(k.privatePerSp));
    } else if (is(Dispatch::kNoPrivate)) {
        uint32_t v[4] = {0, 0, 0, 0};   // SP_CS_PVT_MEM_PARAM, _ADDR lo, hi, _SIZE: no private memory
        stream.registers(REG_A6XX_SP_CS_PVT_MEM_PARAM, v, 4);
        reg(stream, REG_A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, 0);
    }
    loadFrom(stream, kCompute.load, ST6_SHADER, kCompute.block, 0, d.preload, k.code);
    if (k.immediates.count != 0) {
        loadDirect(stream, kCompute, ST6_CONSTANTS, k.immediatesAt, uint32_t((k.immediates.count + 3) / 4), k.immediates.at, k.immediates.count, 4);
    }
    if (d.params >= 0) {
        // struct ir3_driver_params_cs (Mesa ir3_shader.h), as Gallium's ir3_build_driver_params_cs fills it: a kernel whose
        // threadgroup size is a dispatch argument reads it from here, and reads garbage if this is left out
        const uint32_t fibers = k.is & Shader::kDoubled ? 2 * kThreadsizeBase : kThreadsizeBase;
        const uint32_t params[16] = {d.groups[0], d.groups[1], d.groups[2], kDimensions, 0, 0, 0, fibers, d.local[0], d.local[1], d.local[2],
                                     k.is & Shader::kDoubled ? 7u : 6u};   // (the logarithm of the wave's threads)
        loadDirect(stream, kCompute, ST6_CONSTANTS, uint32_t(d.params), 4, params, 16);
    }
    constants(stream, kCompute, k, d.table);
    if (k.buffers != 0) {
        loadFrom(stream, kCompute.load, ST6_IBO, kCompute.block, 0, k.buffers, d.table + compute::kTableIbosAt);
        reg64(stream, REG_A6XX_SP_CS_IBO, d.table + compute::kTableIbosAt);
        reg(stream, REG_A6XX_SP_CS_IBO_COUNT, k.buffers);
    }
    if (k.textures != 0) {
        // Gallium's CS_TEX group, in its order (fd6_texture.cc:593-687): the samplers, their pointer, the textures, their
        // pointer, the count. SP_CS_CONFIG's NTEX (above) stays ir3's num_samp, which counts images too and so may
        // exceed this count, as in every Gallium dispatch of a shader with an image.
        loadFrom(stream, kCompute.load, ST6_SHADER, SB6_CS_TEX, 0, k.textureSamplers, d.table + compute::kTableTexSampAt);
        reg64(stream, REG_A6XX_SP_CS_TEX_SAMP, d.table + compute::kTableTexSampAt);
        loadFrom(stream, kCompute.load, ST6_CONSTANTS, SB6_CS_TEX, 0, k.textures, d.table + compute::kTableTexConstAt);
        reg64(stream, REG_A6XX_SP_CS_TEX_CONST, d.table + compute::kTableTexConstAt);
        reg(stream, REG_A6XX_SP_CS_TEX_COUNT, k.textures);
    }
    if (d.indirect != 0) {
        // the counts into the table's two vec4s, as turnip does for an offset CP_LOAD_STATE6 cannot read from
        // (tu_cmd_buffer.cc:6714-6738): wait for what may still write them, copy, have the copies land and the caches
        // forget the old words, then load each vec4 over what the direct loads above put there (the fourth
        // lanes compute.cpp has written)
        stream.waitForIdle();
        for (uint32_t v = 0; v < 2; v++) {
            for (uint32_t i = 0; i < 3; i++) {
                const uint64_t dst = d.table + compute::kTableIndirectAt + 16 * v + 4 * i, src = d.indirect + 4 * i;
                uint32_t w[5] = {0, uint32_t(dst), uint32_t(dst >> 32), uint32_t(src), uint32_t(src >> 32)};
                stream.packet(CP_MEM_TO_MEM, w, 5);
            }
        }
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
        if (d.counts >= 0) loadFrom(stream, kCompute.load, ST6_CONSTANTS, kCompute.block, uint32_t(d.counts), 1, d.table + compute::kTableIndirectAt);
        if (d.params >= 0) loadFrom(stream, kCompute.load, ST6_CONSTANTS, kCompute.block, uint32_t(d.params), 1, d.table + compute::kTableIndirectAt + 16);
    }
    if (is(Dispatch::kInvalidates)) {
        // what the CPU or a blit wrote last is what the kernel reads
        event(stream, CACHE_INVALIDATE);
    }
    if (is(Dispatch::kMarker)) {
        uint32_t w = setMarker0(RM6_COMPUTE);
        stream.packet(CP_SET_MARKER, &w, 1);
    }
    {
        uint32_t v[7] = {ndrange0(kDimensions, d.local[0], d.local[1], d.local[2]), d.local[0] * d.groups[0], 0, d.local[1] * d.groups[1], 0, d.local[2] * d.groups[2], 0};
        stream.registers(REG_A6XX_HLSQ_CS_NDRANGE_0, v, 7);
        uint32_t ones[3] = {1, 1, 1};
        stream.registers(REG_A6XX_HLSQ_CS_KERNEL_GROUP_X, ones, 3);
    }
    // A program longer than the instruction cache is fetched from memory as it runs, and that fetch is bounds-checked
    // against SP_FS_INSTRLEN of the other register context instead of SP_CS_INSTRLEN (Mesa issue 5892, MR 19023: "affects
    // all known gens"; Gallium's fd6_compute.cc and turnip's tu_dispatch work around it the same way). Measured here:
    // with SP_FS_INSTRLEN left as it was, a 134-unit chain finished with every word wrong and a 492-unit one hung. So the
    // FS length is set to the kernel's and a LABEL event rolls the context before the dispatch, and another after it, so
    // that the write and CP_EXEC_CS cannot race.
    if (is(Dispatch::kLong)) {
        reg(stream, REG_A6XX_SP_FS_INSTRLEN, k.instructions);
        event(stream, LABEL);
    }
    if (d.indirect != 0) {
        uint32_t w[4] = {0, uint32_t(d.indirect), uint32_t(d.indirect >> 32), execCsIndirect3(d.local[0], d.local[1], d.local[2])};
        stream.packet(CP_EXEC_CS_INDIRECT, w, 4);
    } else {
        uint32_t w[4] = {0, d.groups[0], d.groups[1], d.groups[2]};
        stream.packet(CP_EXEC_CS, w, 4);
    }
    if (is(Dispatch::kLong)) {
        event(stream, LABEL);
    }
    stream.waitForIdle();
    // the end, as computerator's cache_flush: the GPU says it is done, the caches are flushed, and the flush is waited for
    const uint64_t ts = d.table + compute::kTableTimestampsAt;
    if (is(Dispatch::kDone)) {
        eventTimestamp(stream, RB_DONE_TS, ts, 1, is(Dispatch::kTimestamps));
        waitForWord(stream, ts, 1);
    }
    if (is(Dispatch::kFlushed)) {
        eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, is(Dispatch::kTimestamps));
        waitForWordAtLeast(stream, ts + 4, 2);
    }
}

}  // namespace arcturus::engine::dispatch_packets

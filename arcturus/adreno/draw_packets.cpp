// A draw's packets (draw_packets.hpp). The register sequence is turnip's with fd6 as the second witness (render.hpp's file
// comment names the functions); every value here cites the line it was read at.
//
// SPDX-License-Identifier: MIT
#include "adreno/draw_packets.hpp"

#include <algorithm>
#include <cmath>

#include "adreno/a6xx.hpp"
#include "adreno/packets.hpp"

namespace arcturus::engine::draw_packets {

namespace {

using namespace a6xx;
using namespace packets;

// A stage's loads and registers. CP_LOAD_STATE6_GEOM for the vertex stage's loads, _FRAG for the fragment stage's
// (tu6_stage2opcode, tu_shader.cc:1349; fd6_stage2opcode, fd6_emit.h:331-334)
struct Stage {
    uint32_t load;
    a6xx_state_block block;
    uint32_t control, instructions, code, stack;   // registers
};
constexpr Stage kVertex = {CP_LOAD_STATE6_GEOM, SB6_VS_SHADER, REG_A6XX_SP_VS_CTRL_REG0, REG_A6XX_SP_VS_INSTRLEN, REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET,
                           REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET};
constexpr Stage kPixel = {CP_LOAD_STATE6_FRAG, SB6_FS_SHADER, REG_A6XX_SP_FS_CTRL_REG0, REG_A6XX_SP_FS_INSTRLEN, REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET,
                          REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET};

void loadFrom(pm4::Stream& st, uint32_t opcode, a6xx_state_type type, a6xx_state_block block, uint32_t to, uint32_t units, uint64_t from) {
    uint32_t w[3] = {loadState6_0(to, type, SS6_INDIRECT, block, units), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)),
                     CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(opcode, w, 3);
}

// UNITS from words in the packet: COUNT at DATA and zeros up to a multiple of ROUND, the two address words zero as Mesa
// writes them
void loadDirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t to, uint32_t units, const uint32_t* data, size_t count, size_t round = 1) {
    static constexpr uint32_t kZeros[4] = {};
    const size_t zeros = (round - count % round) % round;
    const uint32_t w[4] = {pm4::type7(s.load, uint32_t(3 + count + zeros)), loadState6_0(to, type, SS6_DIRECT, s.block, units), 0, 0};
    st.appendWords(w, 4);
    st.appendWords(data, count);
    st.appendWords(kZeros, zeros);
}

// a stage's program and what its code alone decides
void code(pm4::Stream& st, const Stage& s, const Shader& shader, uint32_t control) {
    reg(st, s.control, control);
    reg(st, s.instructions, shader.instructions);
    // (the CS's field helpers: the VS's and the FS's registers lay their fields out the same, and tu6_emit_xs writes
    // every stage's through the VS's)
    regs(st, s.code,
         {0, uint32_t(shader.code), uint32_t(shader.code >> 32), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(shader.privatePerFiber), uint32_t(shader.privateAt),
          uint32_t(shader.privateAt >> 32),
          A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(shader.privatePerSp) | (shader.privatePerWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)});
    reg(st, s.stack, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(shader.privatePerSp));
    loadFrom(st, s.load, ST6_SHADER, s.block, 0, std::min(shader.instructions, kInstrCacheSize), shader.code);
    if (shader.immediates.count != 0) {
        loadDirect(st, s, ST6_CONSTANTS, shader.immediatesAt, uint32_t((shader.immediates.count + 3) / 4), shader.immediates.at, shader.immediates.count, 4);
    }
}

// the constants its buffers hold
void constants(pm4::Stream& stream, const Stage& s, const Shader& shader, uint64_t table) {
    for (size_t i = 0; i < shader.ranges.count; i++) {
        const Range& r = shader.ranges.at[i];
        if (r.copyAt != 0) {
            // (the copy landed before the load reads it: CP_WAIT_MEM_WRITES, then the micro engine caught up, as
            // turnip waits after its own CP_MEM_TO_MEM)
            stream.memcpy(table + r.copyAt, r.from, r.units * 4);
            stream.packet(pm4::kWaitMemWrites, nullptr, 0);
            stream.waitForMe();
        }
        if (r.words.count != 0) {
            loadDirect(stream, s, ST6_CONSTANTS, r.to, r.units, r.words.at, r.words.count);
        } else {
            loadFrom(stream, s.load, ST6_CONSTANTS, s.block, r.to, r.units, r.copyAt != 0 ? table + r.copyAt : r.from);
        }
    }
    // the UBO descriptors from the packet, before the constants in Gallium's order (fd6_emit_user_consts :332-337;
    // the two loads do not overlap, so the order is the witness's and nothing more)
    if (shader.ubos.count != 0) loadDirect(stream, s, ST6_UBO, 0, uint32_t(shader.ubos.count / 2), shader.ubos.at, shader.ubos.count);
}

}  // namespace

void writeCpp(pm4::Stream& stream, pm4::Stream* apart, const Draw& d) {
    auto has = [&](Block b) { return (d.blocks & b) != 0; };
    auto to = [&](Block b) -> pm4::Stream& { return (d.apart & b) != 0 ? *apart : stream; };
    auto is = [&](Draw::Is bit) { return (d.is & bit) != 0; };
    // the UNITS descriptors at AT of the draw's table, and the register that says where they are
    auto descriptors = [&](uint32_t opcode, a6xx_state_type type, a6xx_state_block block, uint32_t units, uint32_t at, uint32_t pointer) {
        loadFrom(stream, opcode, type, block, 0, units, d.table + at);
        reg64(stream, pointer, d.table + at);
    };
    const Fragment& fs = *d.fragment;
    const uint32_t* ij = fs.ij;
    const a6xx_threadsize threads = d.fs.is & Shader::kDoubled ? THREAD128 : THREAD64;
    const bool dual = is(Draw::kDual);
    // 3. what a draw that reads its target waits for (render.cpp says when; the CACHE_INVALIDATE event goes down the
    // pipeline behind the draws before it, as turnip's barrier has it -- its events, then the one wait: the home screen's
    // main pass, 117 draws in 56 tiles, 18.19 ms with a wait before it as well, 17.57 without, its paths the same to the
    // pixel, metal_gmem_cycle=0,1024@20)
    if (d.barrier == Draw::kTileHeavy || d.barrier == Draw::kMemory) stream.waitForIdle();
    if (d.barrier == Draw::kMemory) {
        const uint64_t flushed = d.table + render::kTableFbReadFlushAt;
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, flushed, render::kFbReadFlushValue, false);
        waitForWord(stream, flushed, render::kFbReadFlushValue);
    }
    if (d.barrier != Draw::kNoBarrier) {
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    }
    // 4. no depth attachment (tu6_emit_zs :415-433; fd6 emit_zs(NULL), fd6_gmem.cc:231-247): RB_DEPTH_BUFFER_INFO
    // DEPTH6_NONE with its pitches and bases 0, GRAS_SU_DEPTH_BUFFER_INFO 0, RB_STENCIL_INFO 0
    // With one (tu6_emit_zs :437-475; fd6 emit_zs, fd6_gmem.cc:180-229): DEPTH6_32, the texture's pitch and layer size,
    // its base, BASE_GMEM 0 in sysmem, the same format in GRAS_SU_DEPTH_BUFFER_INFO, the flag buffer 0 (no UBWC), no
    // stencil. A6XX's RB_DEPTH_BUFFER_INFO has no tile field: the RB reads and writes depth TILE6_3, the only layout the
    // hardware has for it (fd6_layout.c:157-164), which is how texture.cpp lays a Depth32Float texture out.
    if (has(kDepth) && d.depth == nullptr) {
        pm4::Stream& st = to(kDepth);
        regs(st, REG_A6XX_RB_DEPTH_BUFFER_INFO, {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE), 0, 0, 0, 0, 0});
        reg(st, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE));
        reg(st, REG_A6XX_RB_STENCIL_INFO, 0);
    } else if (has(kDepth)) {
        pm4::Stream& st = to(kDepth);
        const Depth& z = *d.depth;
        regs(st, REG_A6XX_RB_DEPTH_BUFFER_INFO,
             {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_32), A6XX_RB_DEPTH_BUFFER_PITCH(z.pitch), A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(z.layer),
              uint32_t(z.at), uint32_t(z.at >> 32), z.bin});
        reg(st, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_32));
        regs(st, REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
        if (z.stencilAt != 0) {
            // the S8 plane as a separate stencil buffer (tu6_emit_zs's D32_SFLOAT_S8_UINT branch): SEPARATE_STENCIL, its
            // pitch and layer, its base, its bin; A6XX's RB_STENCIL_INFO has no tile field -- stencil is TILE6_3, as laid out
            regs(st, REG_A6XX_RB_STENCIL_INFO, {A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL, z.stencilPitch >> 6, z.stencilLayer >> 6, uint32_t(z.stencilAt),
                                                uint32_t(z.stencilAt >> 32), z.stencilBin});
        } else {
            reg(st, REG_A6XX_RB_STENCIL_INFO, 0);
        }
    }
    // 5. the colour target (tu6_emit_mrt, tu_cmd_buffer.cc:482-576; r3d_dst, tu_clear_blit.cc:1380-1408; fd6 emit_mrt,
    // fd6_gmem.cc:60-147): RB_MRT[0]'s six registers as one pkt4 (BUF_INFO, PITCH, ARRAY_PITCH, BASE lo/hi, BASE_GMEM;
    // a seventh would land in RB_MRT_CONTROL[1]), SP_FS_MRT_REG[0], the flag buffer's three words 0 (no UBWC; inert
    // while RB_RENDER_CNTL.FLAG_MRTS is clear), GRAS_LRZ_MRT_BUF_INFO_0 the format, dither off, the sRGB bit in both
    // copies, GRAS_MAX_LAYER_INDEX 0
    // ...and RB_MRT[i] / SP_FS_MRT_REG[i] / the flag buffer for each further target the FS writes, the sRGB bit of each
    // in both copies (SRGB_MRTn is bit n in both registers)
    if (has(kColours)) {
        pm4::Stream& st = to(kColours);
        for (uint32_t i = 0; i < d.colours.count; i++) {
            const Colour& c = d.colours.at[i];
            regs(st, regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, i), {c.info, c.pitch, c.layer, c.lo, c.hi, c.bin});
            reg(st, regSpFsMrtReg(i), c.shader);
            regs(st, regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, i), {c.flagLo, c.flagHi, c.flagPitch});
        }
        // (the format alone, and it is the info's lowest field in both)
        reg(st, REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0, d.colours.count != 0 ? d.colours.at[0].info & A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__MASK : 0);
        reg(st, REG_A6XX_RB_DITHER_CNTL, 0);
        reg(st, REG_A6XX_RB_SRGB_CNTL, d.srgb);
        reg(st, REG_A6XX_SP_SRGB_CNTL, d.srgb);
        reg(st, REG_A6XX_GRAS_MAX_LAYER_INDEX, 0);
    }
    // 6. one sample (tu6_emit_msaa, tu_cmd_buffer.cc:892-910; fd6 emit_msaa, fd6_gmem.cc:1037-1061): RAS_MSAA_CNTL 0 and
    // DEST_MSAA_CNTL MSAA_DISABLE in the three blocks, the sample-location configs 0 (fd6_context.cc:300-306),
    // RB_BLIT_GMEM_MSAA_CNTL 0 (fd6's)
    // ...or a multisample pass's count in all three blocks without MSAA_DISABLE, as tu6_emit_msaa writes it: the GRAS
    // covers samples, the RB writes each covered one, the FS still runs once a pixel (no sample shading). The sample
    // configs stay 0, the standard locations (tu6_emit_sample_locations without custom ones).
    if (has(kSamples)) {
        pm4::Stream& st = to(kSamples);
        const a3xx_msaa_samples m = d.samples == 4 ? MSAA_FOUR : d.samples == 2 ? MSAA_TWO : MSAA_ONE;
        regs(st, REG_A6XX_SP_TP_RAS_MSAA_CNTL, {A6XX_SP_TP_RAS_MSAA_CNTL_SAMPLES(m),
                                                    m == MSAA_ONE ? A6XX_SP_TP_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_SP_TP_DEST_MSAA_CNTL_SAMPLES(m)});
        reg(st, REG_A6XX_SP_TP_SAMPLE_CONFIG, 0);
        regs(st, REG_A6XX_GRAS_RAS_MSAA_CNTL, {A6XX_GRAS_RAS_MSAA_CNTL_SAMPLES(m),
                                                   m == MSAA_ONE ? A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(m), 0});   // ..., GRAS_SAMPLE_CONFIG
        regs(st, REG_A6XX_RB_RAS_MSAA_CNTL, {A6XX_RB_RAS_MSAA_CNTL_SAMPLES(m),
                                                 m == MSAA_ONE ? A6XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_RB_DEST_MSAA_CNTL_SAMPLES(m), 0});       // ..., RB_SAMPLE_CONFIG
        reg(st, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, 0);
    }
    // 7. RB_RENDER_CNTL: CCUSINGLECACHELINESIZE 2 in both pipelines (tu_cmd_buffer.cc:633-693; fd6_gmem.cc:531-552), 0 in
    // r3d_dst (tu_clear_blit.cc:1408) -- renderCntlZero for the bisect. A plain type-4: has_cp_reg_write is false here.
    if (has(kRenderControl)) {
        uint32_t flags = 0;
        for (uint32_t i = 0; i < d.colours.count; i++) flags |= d.colours.at[i].flagPitch != 0 ? 1u << i : 0u;
        reg(to(kRenderControl), REG_A6XX_RB_RENDER_CNTL, is(Draw::kNoCacheLines) ? 0u : rbRenderCntlSysmem() | A6XX_RB_RENDER_CNTL_FLAG_MRTS(flags));
    }
    // 8. LRZ off (tu_lrz.cc:936-944 via a zero state; r3d :1622-1623; fd6 build_lrz with no zsbuf, fd6_emit.cc:262-270)
    // and fd6's zeroed LRZ buffer registers (emit_lrz, fd6_gmem.cc:250-260): BASE (2), PITCH, FAST_CLEAR_BUFFER_BASE (2)
    if (has(kLrz)) {
        pm4::Stream& st = to(kLrz);
        reg(st, REG_A6XX_GRAS_LRZ_CNTL, 0);
        reg(st, REG_A6XX_RB_LRZ_CNTL, 0);
        regs(st, REG_A6XX_GRAS_LRZ_BUFFER_BASE, {0, 0, 0, 0, 0});
    }
    // 9. program config (tu6_emit_program_config, tu_pipeline.cc:1272-1300; fd6 setup_config_stateobj, fd6_program.cc:
    // 400-458): HLSQ_INVALIDATE_CMD for the five graphics stages and the 3D IBOs, then SP_xS_CONFIG / HLSQ_xS_CNTL per
    // stage with HS, DS and GS off (NTEX = NSAMP = num_samp = 0; CONSTLEN in the field's units of 4 vec4, the FS's 0 is
    // ENABLED alone), SP_IBO_COUNT 0 (fd6's nibo(fs))
    if (has(kConfig)) {
        pm4::Stream& st = to(kConfig);
        reg(st, REG_A6XX_HLSQ_INVALIDATE_CMD,
            A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
        reg(st, REG_A6XX_SP_VS_CONFIG, spXsConfig(d.vs.samplers, d.vs.samplers, d.vs.buffers));
        reg(st, REG_A6XX_HLSQ_VS_CNTL, hlsqVsCntl(d.vs.constants));
        reg(st, REG_A6XX_SP_HS_CONFIG, 0);
        reg(st, REG_A6XX_HLSQ_HS_CNTL, 0);
        reg(st, REG_A6XX_SP_DS_CONFIG, 0);
        reg(st, REG_A6XX_HLSQ_DS_CNTL, 0);
        reg(st, REG_A6XX_SP_GS_CONFIG, 0);
        reg(st, REG_A6XX_HLSQ_GS_CNTL, 0);
        reg(st, REG_A6XX_SP_FS_CONFIG, spXsConfig(d.fs.samplers, d.fs.samplers, d.fs.buffers));
        reg(st, REG_A6XX_HLSQ_FS_CNTL, hlsqFsCntl(d.fs.constants));
    }
    // the 3D IBO table's count (fd6's nibo(fs); here the larger of the two stages', the table being one), and the table
    // itself: CP_LOAD_STATE6 (the plain opcode) of ST6_SHADER into SB6_IBO, as both witnesses load it (tu_pipeline.cc:
    // 183, fd6_image.cc:308-335 -- bindless there, from the table here, the SP_CS_IBO way), then SP_IBO at it
    // (how many and where: the draw's bindings and its own table -- never APART)
    if (has(kBuffers)) {
        reg(stream, REG_A6XX_SP_IBO_COUNT, d.ibos);
        if (d.ibos != 0) {
            descriptors(CP_LOAD_STATE6, ST6_SHADER, SB6_IBO, d.ibos, kIbosAt, REG_A6XX_SP_IBO);
        }
    }
    // 10. the two programs (tu6_emit_xs, tu_shader.cc:1238-1356; fd6_emit_shader, fd6_program.cc:100-245): CTRL_REG0 (the
    // VS's MERGEDREGS is bit 20 and it has no THREADSIZE; the FS's has THREADSIZE, VARYING, UNK24 always, MERGEDREGS bit
    // 31), INSTRLEN, the 7-register OBJ_START block with the private memory's address and layout (zeros for a stage with
    // none), HW_STACK_OFFSET the per-SP size as turnip writes it (tu_shader.cc:1328-1338), the ST6_SHADER
    // preload of min(instrlen, 127) units from the 128-byte aligned program, the immediates as compute uploads them
    // (ST6_CONSTANTS, direct, at immediatesOffsetVec4)
    // ... then the pushed constant ranges, indirect, as compute uploads them (fd6_emit_user_consts / tu6_emit_xs's ranges,
    // tu_shader.cc:1397-1421) into the stage's own block
    if (has(kVsCode)) {
        code(to(kVsCode), kVertex, d.vs, spVsCtrlReg0(d.vs.full, d.vs.half, d.vs.branches, d.vs.is & Shader::kMerged, d.vs.is & Shader::kEarlyPreamble));
    }
    if (has(kVsConstants)) constants(stream, kVertex, d.vs, d.table);
    // 10a. the VS's driver params, every draw since they are the draw's own (tu6_emit_vs_params, tu_cmd_buffer.cc:
    // 6135-6205: one vec4 of draw id, vertex offset, first instance, 0). The AIR front end reads Metal's [[base_vertex]]
    // as first_vertex and makes [[instance_id]] the hardware's zero-based id plus base_instance, so a VS with either
    // reads these; the vertex offset is the one VFD_INDEX_OFFSET adds, the base vertex of an indexed draw or the
    // vertex start of the other kind, as Vulkan's firstVertex is.
    if (d.params >= 0) {
        const uint32_t params[4] = {0, d.start, d.baseInstance, 0};
        loadDirect(stream, kVertex, ST6_CONSTANTS, uint32_t(d.params), 1, params, 4);
    }
    if (has(kFsCode)) {
        code(to(kFsCode), kPixel, d.fs,
             spFsCtrlReg0(d.fs.full, d.fs.half, d.fs.branches, threads, fs.varyings != 0, d.fs.is & Shader::kWholeQuads, d.fs.is & Shader::kLods,
                          d.fs.is & Shader::kEarlyPreamble, d.fs.is & Shader::kMerged));
    }
    if (has(kFsConstants)) constants(stream, kPixel, d.fs, d.table);
    // 10b. the FS's textures and samplers, Gallium's FS_TEX group in its order (fd6_texture.cc:593-687): the samplers into
    // SB6_FS_TEX as ST6_SHADER (16 bytes a unit), their pointer, the textures as ST6_CONSTANTS (64), their pointer, the
    // count; SP_FS_TEX_COUNT 0 without textures, so that no earlier owner's count is left (the register is context state).
    // SP_FS_CONFIG's NTEX and NSAMP (step 9) stay ir3's num_samp, as compute leaves SP_CS_CONFIG's.
    if (has(kFsTextures)) {
        if (d.fs.textures != 0) {
            descriptors(CP_LOAD_STATE6_FRAG, ST6_SHADER, SB6_FS_TEX, d.fs.textureSamplers, kFsSamplersAt, REG_A6XX_SP_FS_TEX_SAMP);
            descriptors(CP_LOAD_STATE6_FRAG, ST6_CONSTANTS, SB6_FS_TEX, d.fs.textures, kFsTexturesAt, REG_A6XX_SP_FS_TEX_CONST);
        }
        reg(stream, REG_A6XX_SP_FS_TEX_COUNT, d.fs.textures);
    }
    // 10c. the VS's, the same group by CP_LOAD_STATE6_GEOM into SB6_VS_TEX (fd6_texture.cc's VS_TEX); its count as well
    // written 0 without textures, so that no earlier owner's stays
    if (has(kVsTextures)) {
        if (d.vs.textures != 0) {
            descriptors(CP_LOAD_STATE6_GEOM, ST6_SHADER, SB6_VS_TEX, d.vs.textureSamplers, kVsSamplersAt, REG_A6XX_SP_VS_TEX_SAMP);
            descriptors(CP_LOAD_STATE6_GEOM, ST6_CONSTANTS, SB6_VS_TEX, d.vs.textures, kVsTexturesAt, REG_A6XX_SP_VS_TEX_CONST);
        }
        reg(stream, REG_A6XX_SP_VS_TEX_COUNT, d.vs.textures);
    }
    // 11. the vertex fetch with no attributes (tu6_emit_vs, tu_shader.cc:1902-1967; fd6 emit_vs_system_values,
    // fd6_program.cc:510-556): PC/VFD_MULTIVIEW_CNTL 0, VFD_CONTROL_0 0 (no fetches, no decodes), VFD_CONTROL_1 with the
    // VS's vertex and instance id registers (kRegidNone for the rest), the HS/DS/GS id registers all kRegidNone
    // (VFD_CONTROL_2..5 for NULL stages, :1972-2036), VFD_CONTROL_6 0 (no primitive id), VFD_INDEX_OFFSET = vertexStart
    // (added to the vertex id through the static VFD_ADD_OFFSET.VERTEX: Metal's [[vertex_id]] includes it), the instance
    // start 0, PC_RESTART_INDEX all ones (fd6_draw.cc:416-422)
    // With [[stage_in]] attributes: VFD_CONTROL_0 counts them, the decode and destination tables follow by attribute,
    // each used fetch by Metal buffer index (BASE, SIZE to the bound end, STRIDE); the 32 fetch sizes were zeroed at the
    // batch start, so an unused fetch reads nothing (fd6_emit.cc:1056-1059).
    if (has(kFetch)) {
        const VertexFetch& fetch = *d.fetch;
        reg(stream, REG_A6XX_PC_MULTIVIEW_CNTL, 0);
        reg(stream, REG_A6XX_VFD_MULTIVIEW_CNTL, 0);
        regs(stream, REG_A6XX_VFD_CONTROL_0,
             {A6XX_VFD_CONTROL_0_FETCH_CNT(fetch.count) | A6XX_VFD_CONTROL_0_DECODE_CNT(fetch.count),
              vfdControl1(d.vertexId, d.instanceId, kRegidNone, kRegidNone), vfdControl2None(), vfdControl3None(), vfdControl4None(),
              vfdControl5None(), 0});
        if (fetch.count != 0) {
            uint32_t dec[2 * kMaxVertexAttributes], dst[kMaxVertexAttributes];
            for (uint32_t loc = 0; loc < fetch.count; loc++) {
                dec[2 * loc] = fetch.decode[loc];
                dec[2 * loc + 1] = fetch.stepRate[loc];
                dst[loc] = fetch.dest[loc];
            }
            stream.registers(REG_A6XX_VFD_DECODE_INSTR, dec, 2 * fetch.count);
            stream.registers(REG_A6XX_VFD_DEST_CNTL_INSTR, dst, fetch.count);
            for (uint32_t bi = 0; bi < kMaxVertexBuffers; bi++) {
                if ((fetch.usedMask & (1u << bi)) == 0) continue;
                regs(stream, regVfdFetchBase(bi), {uint32_t(fetch.base[bi]), uint32_t(fetch.base[bi] >> 32), fetch.size[bi], fetch.stride[bi]});
            }
        }
        // the vertex id's offset (an indexed draw's base vertex) and the first instance, as tu6_emit_vs_params writes
        // them (tu_cmd_buffer.cc:6178-6180): the fetch of per-instance attributes starts there, while the instance id
        // the VS reads stays zero based and Metal's base is added from the driver params below; the restart index the
        // index type's all-ones (vk_index_to_restart: 0xffff for 16-bit indices, tu_cmd_buffer.cc:2840-2862)
        regs(stream, REG_A6XX_VFD_INDEX_OFFSET, {d.start, d.baseInstance});
        reg(stream, REG_A6XX_PC_RESTART_INDEX, d.indexSize == 2 ? 0xffffu : 0xffffffffu);
    }
    // 12. the VPC link (tu6_emit_vpc, tu_pipeline.cc:890-1070; fd6 emit_vpc, fd6_program.cc:558-908) from render::link's
    // result: SP_VS_OUT_REG two entries a register, SP_VS_VPC_DST_REG four locations a register, VPC_VS_PACK (stride,
    // position location, no point size), the clip and layer registers with every location 0xff and both _V2 copies,
    // GRAS_VS_CL_CNTL and GRAS_VS_LAYER_CNTL 0, PC_VS_OUT_CNTL's stride, SP_VS_PRIMITIVE_CNTL.OUT, the eight interp and
    // eight replace-mode registers all written (fd6's form, emit_interp_state :1365-1370; turnip writes none without
    // varyings and a stale PS_REPL from the window server's RECTLIST blit would corrupt the first varying draw),
    // PC_PS_CNTL 0, and stream-out off as tu6_setup_streamout writes it (tu_pipeline.cc:496-512; type-4 here, not
    // CP_CONTEXT_REG_BUNCH)
    if (has(kVaryings)) {
        pm4::Stream& st = to(kVaryings);
        const Linkage& link = *d.link;
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(st, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(st, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(st, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(st, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(st, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(st, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(st, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(st, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(st, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(st, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(st, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        st.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        st.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(st, REG_A6XX_PC_PS_CNTL, 0);
        reg(st, REG_A6XX_VPC_SO_CNTL, 0);
        reg(st, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(st, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    // 13. the FS's inputs (tu6_emit_fs_inputs, tu_shader.cc:1627-1812; fd6 emit_fs_inputs, fd6_program.cc:921-1112):
    // SP_FS_PREFETCH_CNTL with no prefetch commands and IJ_WRITE_DISABLE when no perspective pixel barycentric is read;
    // the five HLSQ_CONTROL registers (PRIMALLOCTHRESHOLD 7 for this chip; the regids, kRegidNone where unread; the ij
    // registers in ir3_bary order into the register fields' order); HLSQ_FS_CNTL_0; GRAS_CNTL and RB_RENDER_CONTROL0
    // with the same IJ bits and COORD_MASK (IJ_LINEAR_PIXEL also when the FS reads its face or its coordinate: need_size,
    // :1747-1756), RB_RENDER_CONTROL0's UNK10 with varyings, RB_RENDER_CONTROL1 from the face/sample regids; the
    // sample registers (:1773-1782): PER_SAMP_MODE in RB_ and GRAS_SAMPLE_CNTL for a stage that runs once a sample, the
    // sample id's flag where it is read, the fragment coordinate at the sample then (FRAGCOORD_SAMPLE), 0 otherwise;
    // VPC_VAR_DISABLE[0..3] = ~varmask; VPC_CNTL_0 with NUMNONPOSVAR = total_in
    const bool perSamp = fs.is & Fragment::kPerSample;
    const a6xx_fragcoord_sample_mode fragcoordMode = perSamp ? FRAGCOORD_SAMPLE : FRAGCOORD_CENTER;
    const bool needSize = validReg(fs.face) || fs.coordinateMask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, perSamp && validReg(ij[IJ_PERSP_CENTER_RHW]));
    if (has(kFsInputs)) {
        pm4::Stream& st = to(kFsInputs);
        const Linkage& link = *d.link;
        {
            // with the prefetch commands after it in the same pkt4 (fd6 emit_fs_inputs, fd6_program.cc:947-971; A6XX keeps the
            // slots in the command, no SP_FS_BINDLESS_PREFETCH_CMD)
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.prefetches, !validReg(ij[IJ_PERSP_PIXEL]), fs.is & Fragment::kQuadsEnd);
            for (uint32_t i = 0; i < fs.prefetches; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            st.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.prefetches);
        }
        regs(st, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.face, fs.sample, fs.sampleMask, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.coordinate, validReg(fs.coordinate) ? fs.coordinate + 2 : kRegidNone),
              hlsqControl5Reg()});
        reg(st, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(threads, fs.varyings != 0));
        reg(st, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.coordinateMask));
        regs(st, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.coordinateMask, fs.varyings != 0),
              rbRenderControl1(validReg(fs.face), validReg(fs.sample), validReg(fs.sampleMask), validReg(ij[IJ_PERSP_CENTER_RHW]),
                               fragcoordMode)});
        reg(st, REG_A6XX_RB_SAMPLE_CNTL, perSamp ? A6XX_RB_SAMPLE_CNTL_PER_SAMP_MODE : 0u);
        reg(st, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL,
            (validReg(fs.sample) ? A6XX_GRAS_LRZ_PS_INPUT_CNTL_SAMPLEID : 0u) | A6XX_GRAS_LRZ_PS_INPUT_CNTL_FRAGCOORDSAMPLEMODE(fragcoordMode));
        reg(st, REG_A6XX_GRAS_SAMPLE_CNTL, perSamp ? A6XX_GRAS_SAMPLE_CNTL_PER_SAMP_MODE : 0u);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        st.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(st, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.varyings, kLocNone, fs.varyings != 0, kLocNone));
    }
    // 14. the FS's outputs (tu6_emit_fs_outputs, tu_shader.cc:1816-1898; fd6 emit_fs_outputs :1114-1184 and
    // build_prog_fb_rast, fd6_emit.cc:302-350): SP_FS_OUTPUT_CNTL0 with no depth/sample-mask/stencil register, MRT 1 in
    // both CNTL1 copies, SP_FS_OUTPUT_REG[0] the colour register, RENDER_COMPONENTS 0xf for the one target in both
    // copies, RB_FS_OUTPUT_CNTL0 0 (nothing but colour is written)
    // (with MRT n and SP_FS_OUTPUT_REG[0 .. n-1] for an FS that writes n targets: the registers run on from CNTL1)
    if (has(kFsOutputs)) {
        pm4::Stream& st = to(kFsOutputs);
        // (the components of a slot drawn as unwritten -- no attachment for it in this pass -- taken out of the link's)
        uint32_t components = d.link->mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if ((d.written & (1u << i)) == 0) components &= ~(0xfu << (4 * i));
        }
        // (a depth written by the stage, into a pass with a depth attachment: its register, and FRAG_WRITES_Z, as
        // tu6_emit_fs_outputs sets them for a stage writing FRAG_RESULT_DEPTH)
        const bool fragDepth = fs.depth != kRegidNone && is(Draw::kHasDepth);
        uint32_t out[3 + kMaxColorOutputs] = {components, spFsOutputCntl0(fragDepth ? fs.depth : kRegidNone, kRegidNone, kRegidNone, dual),
                                              A6XX_SP_FS_OUTPUT_CNTL1_MRT(d.targets)};
        uint32_t outCount = 3;
        for (uint32_t i = 0; i < d.outputs && i < kMaxColorOutputs; i++) {
            const uint32_t regid = (d.written & (1u << i)) != 0 ? fs.colours[i] : kRegidNone;
            out[outCount++] = spFsOutputReg(regid, fs.half >> i & 1);
        }
        st.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out, outCount);
        regs(st, REG_A6XX_RB_FS_OUTPUT_CNTL0, {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
                                                   A6XX_RB_FS_OUTPUT_CNTL1_MRT(d.targets), components});
    }
    // 15. the rasterizer (tu6_emit_rast, tu_pipeline.cc:3120-3218; fd6_rasterizer.cc:22-140): GRAS_CL_CNTL with Metal's
    // [0, 1] depth (ZERO_GB_SCALE_Z) and VP_CLIP_CODE_IGNORE (0xc0, turnip's for Vulkan); GRAS_SU_CNTL the draw's cull
    // (MTLCullMode Front/Back as CULL_FRONT/CULL_BACK) and its front face: FRONT_CW for Metal's Clockwise. Measured, not
    // reasoned: the negative y scale did suggest the opposite, and probe 9cu found every case inverted that way -- T1,
    // counter-clockwise in Metal's NDC, is removed by a back cull only with FRONT_CW set. The facing is judged before the
    // y flip; half-pixel rectangular lines (0x2010); polygons filled or outlined in VPC and PC both;
    // PC_RASTER_CNTL and VPC_UNKNOWN_9107 0, or their discard bits for a pipeline that rasterizes nothing; point size 1 with turnip's limits; the draw's depth bias; the four shading-rate
    // registers 0 (has_legacy_pipeline_shading_rate); GRAS_SC_CNTL for sysmem (:3351-3380); PC_PRIMITIVE_CNTL_0 0 (the
    // first vertex provokes, no restart)
    if (has(kRaster)) {
        // (a clamped draw is cut at neither depth plane and held to GRAS_CL_Z_CLAMP's and RB_Z_CLAMP's range)
        reg(stream, REG_A6XX_GRAS_CL_CNTL, grasClCntl(true, true, is(Draw::kDepthClamp), is(Draw::kDepthClamp), is(Draw::kDepthClamp)));
        reg(stream, REG_A6XX_GRAS_SU_CNTL, grasSuCntl(d.cull == 1, d.cull == 2, d.winding == 0, 2, RECTANGULAR, is(Draw::kBias)));
        const a6xx_polygon_mode polygons = is(Draw::kOutlined) ? POLYMODE6_LINES : POLYMODE6_TRIANGLES;
        reg(stream, REG_A6XX_VPC_POLYGON_MODE, A6XX_VPC_POLYGON_MODE_MODE(polygons));
        reg(stream, REG_A6XX_PC_POLYGON_MODE, A6XX_PC_POLYGON_MODE_MODE(polygons));
        reg(stream, REG_A6XX_PC_RASTER_CNTL, is(Draw::kDiscarded) ? A6XX_PC_RASTER_CNTL_DISCARD : 0u);
        reg(stream, REG_A6XX_VPC_UNKNOWN_9107, is(Draw::kDiscarded) ? A6XX_VPC_UNKNOWN_9107_RASTER_DISCARD : 0u);
        regs(stream, REG_A6XX_GRAS_SU_POINT_MINMAX, {grasSuPointMinmax(1, 0xffc0), grasSuPointSize(16)});
        // (the slope's scale, the constant in steps of GRAS_SU_DEPTH_BUFFER_INFO's format, the bound: tu6_emit_depth_bias)
        regs(stream, REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE, {fui(d.biasSlope), fui(d.bias), fui(d.biasClamp)});
        reg(stream, REG_A6XX_RB_UNKNOWN_8A00, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A10, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A20, 0);
        reg(stream, REG_A6XX_RB_UNKNOWN_8A30, 0);
        // a framebuffer fetch in raster order, as Metal's programmable blending reads: the rasterizer holds back a
        // fragment over one not yet written and flushes between them (turnip's rasterization_order_attachment_access,
        // tu_pipeline.cc:3351-3380 and 3955-3983: FLUSH_PER_OVERLAP_AND_OVERWRITE in sysmem, FLUSH_PER_OVERLAP in GMEM)
        reg(stream, REG_A6XX_GRAS_SC_CNTL,
            d.order == Draw::kOrderInTile     ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP)
            : d.order == Draw::kOrderInMemory ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
                                              : grasScCntlSysmem());
        // primitive restart on for an indexed draw (Metal restarts at the all-ones index; tu6_draw_common's primitive_restart,
        // :5851-5862, which is off for a draw without indices, where the index register would be stale)
        reg(stream, REG_A6XX_PC_PRIMITIVE_CNTL_0, d.indexSize != 0 ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u);
    }
    // 16. the viewport and the scissors (tu6_emit_viewport, tu_pipeline.cc:2432-2540; tu6_emit_scissor :2657-2688):
    // GRAS_CL_VPORT[0]'s six floats with Metal's NEGATIVE y scale (viewportWords: NDC y up, row 0 at the top -- reasoning
    // from the convention, which the probe's orientation line measures), the viewport scissor as the viewport's integer
    // rectangle with BR inclusive, the Z clamps znear..zfar in both GRAS and RB, the guardband from the offsets and scales
    // (fd_calc_guardband; MAX_GB for a 64x64 viewport), the screen scissor as Metal's scissor rectangle (the whole target
    // when none), BR inclusive (both witnesses: the fd6 'off by one' in a6xx-draw.md was spurious)
    if (has(kViewport)) {
        const Viewport& vp = d.viewport;
        const Scissor& sc = d.scissor;
        const ViewportWords v = viewportWords(vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar);
        regs(stream, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0), {v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale});
        const uint32_t vx0 = uint32_t(std::max(0.0, std::floor(vp.x))), vy0 = uint32_t(std::max(0.0, std::floor(vp.y)));   // (clamped to the window)
        const uint32_t vx1 = uint32_t(std::min(double(d.width), std::ceil(vp.x + vp.width))) - 1, vy1 = uint32_t(std::min(double(d.height), std::ceil(vp.y + vp.height))) - 1;
        regs(stream, regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0), {scissorXY(vx0, vy0), scissorXY(vx1, vy1)});
        const float zmin = float(std::min(vp.znear, vp.zfar)), zmax = float(std::max(vp.znear, vp.zfar));
        regs(stream, regGrasClZClamp(REG_A6XX_GRAS_CL_Z_CLAMP_MIN, 0), {fui(zmin), fui(zmax)});
        reg(stream, REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ, guardbandClipAdj(vp.x + vp.width / 2, vp.width / 2, vp.y + vp.height / 2, -vp.height / 2));
        regs(stream, REG_A6XX_RB_Z_CLAMP_MIN, {fui(zmin), fui(zmax)});
        regs(stream, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0), {scissorXY(sc.x, sc.y), scissorXY(sc.x + sc.width - 1, sc.y + sc.height - 1)});
    }
    // 17. blending off, depth and stencil off (tu_pipeline.cc:2980-3062, 3240-3331; fd6_blend.cc:45-150; fd6_zsa.cc):
    // SP_BLEND_CNTL UNK8 (both pipelines; r3d 0), RB_BLEND_CNTL with every sample and turnip's INDEPENDENT_BLEND,
    // RB_MRT_CONTROL[0] the four-component write mask alone (0x780: turnip's ROP_CLEAR in the inert ROP_CODE field, not
    // fd6's ROP_COPY), RB_MRT_BLEND_CONTROL[0] 0, the blend constant 0, the alpha test off, the depth and stencil
    // registers 0 (EARLY_Z depth plane as r3d; pipelines with depth off write LATE_Z), Z bounds 0..1
    if (has(kBlending)) {
        const bool toCoverage = is(Draw::kToCoverage), depthTest = is(Draw::kDepthTest), depthWrite = is(Draw::kDepthWrite), stencil = is(Draw::kStencil);
        // (ENABLE_BLEND is a mask of the targets that blend, one bit each; RB_MRT_CONTROL / BLEND_CONTROL per target)
        reg(stream, REG_A6XX_SP_BLEND_CNTL,
            A6XX_SP_BLEND_CNTL_ENABLE_BLEND(d.blended) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u) |
                (toCoverage ? A6XX_SP_BLEND_CNTL_ALPHA_TO_COVERAGE : 0u));
        reg(stream, REG_A6XX_RB_BLEND_CNTL,
            rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(d.blended) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u) |
                (toCoverage ? A6XX_RB_BLEND_CNTL_ALPHA_TO_COVERAGE : 0u) | (is(Draw::kToOne) ? A6XX_RB_BLEND_CNTL_ALPHA_TO_ONE : 0u));
        for (uint32_t i = 0; i < d.blends.count; i++) {
            regs(stream, regRbMrt(REG_A6XX_RB_MRT_CONTROL, i), {d.blends.at[i].control, d.blends.at[i].factors});
        }
        // the blend constants as floats (tu6_emit_blend_constants), RB_ALPHA_CONTROL 0 after them
        regs(stream, REG_A6XX_RB_BLEND_RED_F32, {fui(d.blendColour[0]), fui(d.blendColour[1]), fui(d.blendColour[2]), fui(d.blendColour[3]), 0});
        // the depth test (tu6_emit_depth_stencil, tu_pipeline.cc:3300-3332: Z_READ with the test, Z_WRITE only with it)
        // and the Z mode (tu6_build_depth_plane_z_mode, tu_cmd_buffer.cc:5538-5583: LATE_Z with the test off or a kill
        // that writes depth, or alpha to coverage, which is as good as one; EARLY_Z otherwise); with no depth attachment r3d's zeros and EARLY_Z, as measured
        const bool stencilWrites = stencil && (d.front.writeMask != 0 || d.back.writeMask != 0);
        // (a stage declared [[early_fragment_tests]] is tested first whatever it does: a fragment it discards has written
        // its depth -- "User defined early tests take precedence above all else")
        const a6xx_ztest_mode zmode = !is(Draw::kHasDepth) || (fs.is & Fragment::kTestedEarly) ? A6XX_EARLY_Z
                                      : (!depthTest && !stencil) || toCoverage || ((fs.is & Fragment::kDiscards) && (depthWrite || stencilWrites)) || fs.depth != kRegidNone
                                          ? A6XX_LATE_Z
                                          : A6XX_EARLY_Z;
        const uint32_t depthCntl = !is(Draw::kHasDepth) ? 0u
                                   : (depthTest ? A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A6XX_RB_DEPTH_CNTL_Z_READ_ENABLE : 0u) |
                                         (depthTest && depthWrite ? A6XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE : 0u) |
                                         (is(Draw::kDepthClamp) ? A6XX_RB_DEPTH_CNTL_Z_CLAMP_ENABLE : 0u) |
                                         A6XX_RB_DEPTH_CNTL_ZFUNC(adreno_compare_func(d.compare));
        regs(stream, REG_A6XX_RB_DEPTH_PLANE_CNTL, {A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode), depthCntl});   // ..., RB_DEPTH_CNTL
        regs(stream, REG_A6XX_GRAS_SU_DEPTH_CNTL, {depthTest && is(Draw::kHasDepth) ? A6XX_GRAS_SU_DEPTH_CNTL_Z_TEST_ENABLE : 0u,
                                                  stencil ? A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE : 0u});   // ..., GRAS_SU_STENCIL_CNTL
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL, A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
        // the stencil test (tu6_emit_stencil_*, tu_pipeline.cc: both faces enabled and read, each face's function and
        // three operations; the references, read masks and write masks front | back << 8)
        if (stencil) {
            const StencilFace &f = d.front, &bk = d.back;
            reg(stream, REG_A6XX_RB_STENCIL_CONTROL,
                A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE | A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A6XX_RB_STENCIL_CONTROL_STENCIL_READ |
                    A6XX_RB_STENCIL_CONTROL_FUNC(adreno_compare_func(f.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL(adreno_stencil_op(f.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS(adreno_stencil_op(f.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL(adreno_stencil_op(f.depthFail)) |
                    A6XX_RB_STENCIL_CONTROL_FUNC_BF(adreno_compare_func(bk.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL_BF(adreno_stencil_op(bk.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS_BF(adreno_stencil_op(bk.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL_BF(adreno_stencil_op(bk.depthFail)));
            regs(stream, REG_A6XX_RB_STENCILREF, {(d.frontReference & 0xffu) | (d.backReference & 0xffu) << 8, (f.readMask & 0xffu) | (bk.readMask & 0xffu) << 8,
                                                  (f.writeMask & 0xffu) | (bk.writeMask & 0xffu) << 8});
        } else {
            reg(stream, REG_A6XX_RB_STENCIL_CONTROL, 0);
            regs(stream, REG_A6XX_RB_STENCILREF, {0, 0, 0});   // ..., RB_STENCILMASK, RB_STENCILWRMASK
        }
        regs(stream, REG_A6XX_RB_Z_BOUNDS_MIN, {fui(0.0f), fui(1.0f)});
    }
    // 18. the draw (r3d_run, tu_clear_blit.cc:1661-1670; tu_CmdDraw :6209-6227; fd6 draw_emit, fd6_draw.cc:170-180):
    // CP_DRAW_INDX_OFFSET's 3-word form, the indices generated (AUTO_INDEX), IGNORE_VISIBILITY as r3d (the pipelines'
    // USE_VISIBILITY under visCullUse: with CP_SET_VISIBILITY_OVERRIDE 1 either should draw; unmeasured), one instance
    // An indexed draw is the 7-word form (tu_CmdDrawIndexed, :6291-6297): DI_SRC_SEL_DMA with the index size, the
    // instances, the index count, FIRST_INDX 0 (the offset is in the base), the index buffer's address past the offset,
    // and MAX_INDICES, how many indices it holds from there (the CP reads none past it)
    // an occlusion query (turnip's emit_begin_occlusion_query, A6XX path): the word zeroed when the encoder first counts
    // into it, then the running sample count's snapshot before the draw; after it the second snapshot, a wait for both
    // to land, and the word += end - begin
    const uint64_t snapshots = d.table + render::kTableVisibilityAt, result = d.counted;
    if (result != 0) {
        if (is(Draw::kCountFromZero)) {
            uint32_t w[4] = {uint32_t(result), uint32_t(result >> 32), 0, 0};
            stream.packet(pm4::kMemWrite, w, 4);
        }
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, snapshots);
        event(stream, ZPASS_DONE);
    }
    const uint32_t from = drawIndxOffset0(pc_di_primtype(d.primitive), d.indexSize != 0 ? DI_SRC_SEL_DMA : DI_SRC_SEL_AUTO_INDEX,
                                          is(Draw::kByVisibility) ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                          (d.indexSize != 0 ? CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(d.indexSize == 2 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT) : 0u);
    if (d.arguments != 0) {
        // tu_CmdDrawIndirect / tu_CmdDrawIndexedIndirect (tu_cmd_buffer.cc:6385-6423): one draw, the CP reading its
        // words, setting VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET, and writing the VS's params at DST_OFF
        const uint32_t dstOff = d.params > 0 ? uint32_t(d.params) : 0;
        if (d.indexSize != 0) {
            uint32_t w[9] = {from, drawIndirectMulti1(INDIRECT_OP_INDEXED, dstOff), 1, uint32_t(d.indices), uint32_t(d.indices >> 32), d.maxIndices,
                             uint32_t(d.arguments), uint32_t(d.arguments >> 32), 20};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 9);
        } else {
            uint32_t w[6] = {from, drawIndirectMulti1(INDIRECT_OP_NORMAL, dstOff), 1, uint32_t(d.arguments), uint32_t(d.arguments >> 32), 16};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 6);
        }
    } else if (d.indexSize != 0) {
        uint32_t w[7] = {from, d.instances, d.count, 0, uint32_t(d.indices), uint32_t(d.indices >> 32), d.maxIndices};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 7);
    } else {
        uint32_t w[3] = {from, d.instances, d.count};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 3);
    }
    if (result != 0) {
        // ZPASS_DONE's copy lands when the RB has it, not when the CP moves on: the end word is set to all ones first and
        // waited on until it is something else, as turnip does, before the CP reads it (on the phone, without that wait
        // every result came out as the count plus one and the same 0x204cc00e78bf7385)
        const uint64_t end = snapshots + render::kVisibilityEndAt;
        uint32_t ones[4] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
        stream.packet(pm4::kMemWrite, ones, 4);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, end);
        event(stream, ZPASS_DONE);
        waitForWordNot(stream, end, ~0u);
        uint32_t w[9] = {CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C, uint32_t(result), uint32_t(result >> 32), uint32_t(result), uint32_t(result >> 32),
                         uint32_t(end), uint32_t(end >> 32), uint32_t(snapshots), uint32_t(snapshots >> 32)};
        stream.packet(CP_MEM_TO_MEM, w, 9);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
    }
}

}  // namespace arcturus::engine::draw_packets

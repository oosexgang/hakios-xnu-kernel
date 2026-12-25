//! The registers and packets of an Adreno A6xx that are written from here, by Mesa's names: `adreno/a6xx.hpp`
//! has the line of Mesa each comes from, and the reasons. `tests/rust_test.cpp` holds the packets made of them to the
//! C++ ones', word by word, so a number that is not that header's is found there.
#![allow(missing_docs)] // (a register's name is what there is to say)

pub const HLSQ_INVALIDATE_CMD: u32 = 0xbb08;
pub const SP_TP_BORDER_COLOR_BASE_ADDR: u32 = 0xb302;
pub const SP_PS_TP_BORDER_COLOR_BASE_ADDR: u32 = 0xb180;
pub const RB_CCU_CNTL: u32 = 0x8e07;
pub const GRAS_SC_WINDOW_SCISSOR_TL: u32 = 0x80f0;
pub const GRAS_2D_RESOLVE_CNTL_1: u32 = 0x840a;
pub const RB_WINDOW_OFFSET: u32 = 0x8890;
pub const RB_WINDOW_OFFSET2: u32 = 0x88d4;
pub const SP_WINDOW_OFFSET: u32 = 0xb4d1;
pub const SP_TP_WINDOW_OFFSET: u32 = 0xb307;
pub const GRAS_BIN_CONTROL: u32 = 0x80a1;
pub const RB_BIN_CONTROL: u32 = 0x8800;
pub const RB_BIN_CONTROL2: u32 = 0x88d3;
pub const RB_2D_UNKNOWN_8C01: u32 = 0x8c01;
pub const RB_2D_BLIT_CNTL: u32 = 0x8c00;
pub const GRAS_2D_BLIT_CNTL: u32 = 0x8400;
pub const SP_2D_DST_FORMAT: u32 = 0xacc0;
pub const GRAS_2D_DST_TL: u32 = 0x8405;
pub const RB_2D_SRC_SOLID_C0: u32 = 0x8c2c;
pub const RB_2D_DST_INFO: u32 = 0x8c17;
pub const RB_2D_DST_FLAGS: u32 = 0x8c20;
pub const GRAS_2D_SRC_TL_X: u32 = 0x8401;
pub const SP_PS_2D_SRC_INFO: u32 = 0xb4c0;
pub const SP_PS_2D_SRC_FLAGS: u32 = 0xb4ca;
// (a draw's, by their numbers)
pub const GRAS_CL_CNTL: u32 = 0x8000;
pub const GRAS_VS_CL_CNTL: u32 = 0x8001;
pub const GRAS_MAX_LAYER_INDEX: u32 = 0x8004;
pub const GRAS_CNTL: u32 = 0x8005;
pub const GRAS_CL_GUARDBAND_CLIP_ADJ: u32 = 0x8006;
pub const GRAS_CL_VPORT_XOFFSET: u32 = 0x8010;
pub const GRAS_CL_Z_CLAMP_MIN: u32 = 0x8070;
pub const GRAS_SU_CNTL: u32 = 0x8090;
pub const GRAS_SU_POINT_MINMAX: u32 = 0x8091;
pub const GRAS_SU_DEPTH_PLANE_CNTL: u32 = 0x8094;
pub const GRAS_SU_POLY_OFFSET_SCALE: u32 = 0x8095;
pub const GRAS_SU_DEPTH_BUFFER_INFO: u32 = 0x8098;
pub const GRAS_VS_LAYER_CNTL: u32 = 0x809b;
pub const GRAS_SC_CNTL: u32 = 0x80a0;
pub const GRAS_RAS_MSAA_CNTL: u32 = 0x80a2;
pub const GRAS_SC_SCREEN_SCISSOR_TL: u32 = 0x80b0;
pub const GRAS_SC_VIEWPORT_SCISSOR_TL: u32 = 0x80d0;
pub const GRAS_LRZ_CNTL: u32 = 0x8100;
pub const GRAS_LRZ_PS_INPUT_CNTL: u32 = 0x8101;
pub const GRAS_LRZ_MRT_BUF_INFO_0: u32 = 0x8102;
pub const GRAS_LRZ_BUFFER_BASE: u32 = 0x8103;
pub const GRAS_SAMPLE_CNTL: u32 = 0x8109;
pub const GRAS_SU_DEPTH_CNTL: u32 = 0x8114;
pub const RB_RENDER_CNTL: u32 = 0x8801;
pub const RB_RAS_MSAA_CNTL: u32 = 0x8802;
pub const RB_RENDER_CONTROL0: u32 = 0x8809;
pub const RB_FS_OUTPUT_CNTL0: u32 = 0x880b;
pub const RB_DITHER_CNTL: u32 = 0x880e;
pub const RB_SRGB_CNTL: u32 = 0x880f;
pub const RB_SAMPLE_CNTL: u32 = 0x8810;
pub const RB_MRT_CONTROL: u32 = 0x8820;
pub const RB_MRT_BUF_INFO: u32 = 0x8822;
pub const RB_BLEND_RED_F32: u32 = 0x8860;
pub const RB_BLEND_CNTL: u32 = 0x8865;
pub const RB_DEPTH_PLANE_CNTL: u32 = 0x8870;
pub const RB_DEPTH_BUFFER_INFO: u32 = 0x8872;
pub const RB_Z_BOUNDS_MIN: u32 = 0x8878;
pub const RB_STENCIL_CONTROL: u32 = 0x8880;
pub const RB_STENCIL_INFO: u32 = 0x8881;
pub const RB_STENCILREF: u32 = 0x8887;
pub const RB_SAMPLE_COUNT_CONTROL: u32 = 0x8891;
pub const RB_LRZ_CNTL: u32 = 0x8898;
pub const RB_Z_CLAMP_MIN: u32 = 0x88c0;
pub const RB_BLIT_GMEM_MSAA_CNTL: u32 = 0x88d5;
pub const RB_DEPTH_FLAG_BUFFER_BASE: u32 = 0x8900;
pub const RB_MRT_FLAG_BUFFER_ADDR: u32 = 0x8903;
pub const RB_SAMPLE_COUNT_ADDR: u32 = 0x8927;
pub const RB_UNKNOWN_8A00: u32 = 0x8a00;
pub const RB_UNKNOWN_8A10: u32 = 0x8a10;
pub const RB_UNKNOWN_8A20: u32 = 0x8a20;
pub const RB_UNKNOWN_8A30: u32 = 0x8a30;
pub const VPC_VS_CLIP_CNTL: u32 = 0x9101;
pub const VPC_VS_LAYER_CNTL: u32 = 0x9104;
pub const VPC_UNKNOWN_9107: u32 = 0x9107;
pub const VPC_POLYGON_MODE: u32 = 0x9108;
pub const VPC_VARYING_INTERP_MODE: u32 = 0x9200;
pub const VPC_VARYING_PS_REPL_MODE: u32 = 0x9208;
pub const VPC_VAR_DISABLE: u32 = 0x9212;
pub const VPC_SO_CNTL: u32 = 0x9216;
pub const VPC_VS_PACK: u32 = 0x9301;
pub const VPC_CNTL_0: u32 = 0x9304;
pub const VPC_SO_STREAM_CNTL: u32 = 0x9305;
pub const VPC_VS_CLIP_CNTL_V2: u32 = 0x9311;
pub const VPC_VS_LAYER_CNTL_V2: u32 = 0x9314;
pub const PC_RESTART_INDEX: u32 = 0x9803;
pub const PC_PS_CNTL: u32 = 0x9806;
pub const PC_SO_STREAM_CNTL: u32 = 0x9808;
pub const PC_RASTER_CNTL: u32 = 0x9980;
pub const PC_POLYGON_MODE: u32 = 0x9981;
pub const PC_PRIMITIVE_CNTL_0: u32 = 0x9b00;
pub const PC_VS_OUT_CNTL: u32 = 0x9b01;
pub const PC_MULTIVIEW_CNTL: u32 = 0x9b07;
pub const VFD_CONTROL_0: u32 = 0xa000;
pub const VFD_MULTIVIEW_CNTL: u32 = 0xa008;
pub const VFD_INDEX_OFFSET: u32 = 0xa00e;
pub const VFD_FETCH_BASE: u32 = 0xa010;
pub const VFD_DECODE_INSTR: u32 = 0xa090;
pub const VFD_DEST_CNTL_INSTR: u32 = 0xa0d0;
pub const SP_VS_CTRL_REG0: u32 = 0xa800;
pub const SP_VS_PRIMITIVE_CNTL: u32 = 0xa802;
pub const SP_VS_OUT_REG: u32 = 0xa803;
pub const SP_VS_VPC_DST_REG: u32 = 0xa813;
pub const SP_VS_OBJ_FIRST_EXEC_OFFSET: u32 = 0xa81b;
pub const SP_VS_TEX_COUNT: u32 = 0xa822;
pub const SP_VS_CONFIG: u32 = 0xa823;
pub const SP_VS_INSTRLEN: u32 = 0xa824;
pub const SP_VS_PVT_MEM_HW_STACK_OFFSET: u32 = 0xa825;
pub const SP_HS_CONFIG: u32 = 0xa83b;
pub const SP_DS_CONFIG: u32 = 0xa863;
pub const SP_GS_CONFIG: u32 = 0xa894;
pub const SP_VS_TEX_SAMP: u32 = 0xa8a0;
pub const SP_VS_TEX_CONST: u32 = 0xa8a8;
pub const SP_FS_CTRL_REG0: u32 = 0xa980;
pub const SP_FS_OBJ_FIRST_EXEC_OFFSET: u32 = 0xa982;
pub const SP_BLEND_CNTL: u32 = 0xa989;
pub const SP_SRGB_CNTL: u32 = 0xa98a;
pub const SP_FS_RENDER_COMPONENTS: u32 = 0xa98b;
pub const SP_FS_MRT_REG: u32 = 0xa996;
pub const SP_FS_PREFETCH_CNTL: u32 = 0xa99e;
pub const SP_FS_TEX_COUNT: u32 = 0xa9a7;
pub const SP_FS_PVT_MEM_HW_STACK_OFFSET: u32 = 0xa9a9;
pub const SP_FS_TEX_SAMP: u32 = 0xa9e0;
pub const SP_FS_TEX_CONST: u32 = 0xa9e4;
pub const SP_CS_CTRL_REG0: u32 = 0xa9b0;
pub const SP_CS_CTRL_REG1: u32 = 0xa9b1;
pub const SP_CS_OBJ_FIRST_EXEC_OFFSET: u32 = 0xa9b3;
pub const SP_CS_PVT_MEM_PARAM: u32 = 0xa9b6;
pub const SP_CS_TEX_COUNT: u32 = 0xa9ba;
pub const SP_CS_CONFIG: u32 = 0xa9bb;
pub const SP_CS_INSTRLEN: u32 = 0xa9bc;
pub const SP_CS_PVT_MEM_HW_STACK_OFFSET: u32 = 0xa9bd;
pub const SP_CS_CNTL_0: u32 = 0xa9c2;
pub const SP_CS_TEX_SAMP: u32 = 0xa9e2;
pub const SP_CS_TEX_CONST: u32 = 0xa9e6;
pub const SP_CS_IBO: u32 = 0xa9f2;
pub const SP_CS_IBO_COUNT: u32 = 0xaa00;
pub const SP_MODE_CONTROL: u32 = 0xab00;
pub const SP_FS_CONFIG: u32 = 0xab04;
pub const SP_FS_INSTRLEN: u32 = 0xab05;
pub const SP_IBO: u32 = 0xab1a;
pub const SP_IBO_COUNT: u32 = 0xab20;
pub const SP_FLOAT_CNTL: u32 = 0xae04;
pub const SP_PERFCTR_ENABLE: u32 = 0xae0f;
pub const SP_TP_RAS_MSAA_CNTL: u32 = 0xb300;
pub const SP_TP_SAMPLE_CONFIG: u32 = 0xb304;
pub const SP_TP_MODE_CNTL: u32 = 0xb309;
pub const HLSQ_VS_CNTL: u32 = 0xb800;
pub const HLSQ_HS_CNTL: u32 = 0xb801;
pub const HLSQ_DS_CNTL: u32 = 0xb802;
pub const HLSQ_GS_CNTL: u32 = 0xb803;
pub const HLSQ_FS_CNTL_0: u32 = 0xb980;
pub const HLSQ_CONTROL_1_REG: u32 = 0xb982;
pub const HLSQ_CS_CNTL: u32 = 0xb987;
pub const HLSQ_CS_NDRANGE_0: u32 = 0xb990;
pub const HLSQ_CS_CNTL_0: u32 = 0xb997;
pub const HLSQ_CS_KERNEL_GROUP_X: u32 = 0xb999;
pub const HLSQ_CS_CTRL_REG1: u32 = 0xb9d0;
pub const HLSQ_FS_CNTL: u32 = 0xbb10;
// (a tiled pass's)
/// `VSC_STATE[pipe]`: a bit for each of its tiles that a primitive reaches
pub const VSC_STATE: u32 = 0xc38;
pub const VSC_BIN_SIZE: u32 = 0xc02;
pub const VSC_DRAW_STRM_SIZE_ADDRESS: u32 = 0xc03;
pub const VSC_BIN_COUNT: u32 = 0xc06;
pub const VSC_PIPE_CONFIG_REG: u32 = 0xc10;
pub const VSC_PRIM_STRM_ADDRESS: u32 = 0xc30;
pub const VSC_DRAW_STRM_ADDRESS: u32 = 0xc34;
pub const RB_UNKNOWN_88D0: u32 = 0x88d0;
pub const RB_BLIT_SCISSOR_TL: u32 = 0x88d1;
pub const RB_BLIT_BASE_GMEM: u32 = 0x88d6;
pub const RB_BLIT_DST_INFO: u32 = 0x88d7;
pub const RB_BLIT_FLAG_DST: u32 = 0x88dc;
pub const RB_BLIT_CLEAR_COLOR_DW0: u32 = 0x88df;
pub const RB_BLIT_INFO: u32 = 0x88e3;
pub const PC_POWER_CNTL: u32 = 0x9805;
pub const VFD_MODE_CNTL: u32 = 0xa007;
pub const VFD_POWER_CNTL: u32 = 0xa0f8;
/// `VFD_FETCH[i].SIZE`, `i` below [`VFD_FETCHES`]
pub const VFD_FETCH_SIZE: u32 = 0xa012;
pub const VFD_FETCH_STRIDE: u32 = 4;
pub const VFD_FETCHES: u32 = 32;

pub const CP_NOP: u32 = 0x10;
pub const CP_WAIT_MEM_GTE: u32 = 0x14;
pub const CP_SKIP_IB2_ENABLE_GLOBAL: u32 = 0x1d;
pub const CP_WAIT_FOR_IDLE: u32 = 0x26;
pub const CP_BLIT: u32 = 0x2c;
pub const CP_WAIT_REG_MEM: u32 = 0x3c;
pub const CP_WAIT_MEM_WRITES: u32 = 0x12;
pub const CP_WAIT_FOR_ME: u32 = 0x13;
pub const CP_DRAW_INDIRECT_MULTI: u32 = 0x2a;
pub const CP_LOAD_STATE6_GEOM: u32 = 0x32;
pub const CP_EXEC_CS: u32 = 0x33;
pub const CP_LOAD_STATE6_FRAG: u32 = 0x34;
pub const CP_LOAD_STATE6: u32 = 0x36;
pub const CP_DRAW_INDX_OFFSET: u32 = 0x38;
pub const CP_MEM_WRITE: u32 = 0x3d;
pub const CP_MEM_TO_MEM: u32 = 0x73;
pub const CP_MEMCPY: u32 = 0x75;
pub const CP_SET_BIN_DATA5_OFFSET: u32 = 0x2e;
pub const CP_SET_BIN_DATA5: u32 = 0x2f;
pub const CP_REG_TEST: u32 = 0x39;
pub const CP_REG_TO_MEM: u32 = 0x3e;
pub const CP_INDIRECT_BUFFER: u32 = 0x3f;
pub const CP_COND_WRITE5: u32 = 0x45;
pub const CP_COND_REG_EXEC: u32 = 0x47;
pub const CP_EXEC_CS_INDIRECT: u32 = 0x41;
pub const CP_SET_DRAW_STATE: u32 = 0x43;
pub const CP_EVENT_WRITE: u32 = 0x46;
pub const CP_SET_MODE: u32 = 0x63;
pub const CP_SET_VISIBILITY_OVERRIDE: u32 = 0x64;
pub const CP_SET_MARKER: u32 = 0x65;

/// What `CP_EVENT_WRITE` tells the GPU to do.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Event {
    CacheFlushTs = 0x04,
    SamplesPassed = 0x15,
    RbDoneTs = 0x16,
    InvalidateDepth = 0x18,
    InvalidateColour = 0x19,
    ResolveTs = 0x1a,
    FlushDepthTs = 0x1c,
    FlushColourTs = 0x1d,
    Blit = 0x1e,
    LrzFlush = 0x26,
    /// (nameless in Mesa: around the binning pass's draws)
    BinningStarts = 0x2c,
    BinningEnds = 0x2d,
    CacheInvalidate = 0x31,
    /// (nothing, but the registers go on to their other set)
    Label = 0x3f,
}

/// `HLSQ_INVALIDATE_CMD`: every kind of pending load
pub const INVALIDATE_ALL: u32 = 0xf_ffff;
/// `RB_CCU_CNTL` for drawing to memory, and its `CONCURRENT_RESOLVE`
pub const CCU_SYSMEM: u32 = 0x1000_0000;
/// ...for drawing in tiles: the colour cache in the last quarter of what it has there
pub const CCU_TILES: u32 = 0x3c40_0000;
pub const CCU_CONCURRENT_RESOLVE: u32 = 4;
/// `CP_SET_DRAW_STATE`: no group of state left on
pub const DISABLE_ALL_GROUPS: u32 = 0x4_0000;
/// ...a group that is run again even if it was set before; and one for the binning pass, the tiles and memory
pub const CP_SET_DRAW_STATE_DIRTY: u32 = 0x1_0000;
pub const CP_SET_DRAW_STATE_ALL_MODES: u32 = 0x70_0000;
/// `GRAS_BIN_CONTROL` with no bins, drawing to memory; and turnip's LRZ feedback mask
pub const BINS_SYSMEM: u32 = 0xc0_0000;
pub const BINS_LRZ_FEEDBACK: u32 = 0x300_0000;
/// `CP_SET_MARKER`: `RM6_DIRECT_RENDER`
pub const DIRECT_RENDER: u32 = 1;
/// ...`RM6_COMPUTE`
pub const COMPUTE: u32 = 8;
/// `CP_BLIT`: `BLIT_OP_SCALE`
pub const BLIT_SCALE: u32 = 3;
/// `CP_WAIT_REG_MEM`: until the word in memory is equal, or is not, looked at every 16 cycles
pub const WAIT_MEMORY_EQUAL: u32 = 0x13;
pub const WAIT_MEMORY_NOT_EQUAL: u32 = 0x14;
pub const DELAY_CYCLES: u32 = 16;

/// What a batch starts from (`fd6_emit_static_regs`): registers and their values, up to `CP_SET_DRAW_STATE`
pub const STATIC: [(u32, u32); 53] = [
    (0x8e04, 0x410_0000), // RB_DBG_ECO_CNTL
    (0xae04, 8), // SP_FLOAT_CNTL
    (0xae00, 6), // SP_DBG_ECO_CNTL
    (0xae0f, 0x3f), // SP_PERFCTR_ENABLE
    (0xb605, 0x44), // TPL1_UNKNOWN_B605
    (0xb600, 0x500_8000), // TPL1_DBG_ECO_CNTL
    (0xbe00, 0x80), // HLSQ_UNKNOWN_BE00
    (0xbe01, 0), // HLSQ_UNKNOWN_BE01
    (0x9600, 0x200_0000), // VPC_DBG_ECO_CNTL
    (0x8600, 0), // GRAS_DBG_ECO_CNTL
    (0xbe04, 0), // HLSQ_DBG_ECO_CNTL
    (0xae03, 0x1400), // SP_CHICKEN_BITS
    (0xab20, 0), // SP_IBO_COUNT
    (0xb182, 0), // SP_UNKNOWN_B182
    (0xbb11, 0), // HLSQ_SHARED_CONSTS
    (0xe12, 1), // UCHE_UNKNOWN_0E12
    (0xe19, 0x84), // UCHE_CLIENT_PF
    (0x8e01, 0), // RB_UNKNOWN_8E01
    (0xa9a8, 0), // SP_UNKNOWN_A9A8
    (0xab00, 5), // SP_MODE_CONTROL
    (0xa009, 1), // VFD_ADD_OFFSET
    (0x9107, 0), // VPC_UNKNOWN_9107
    (0x8811, 0x10), // RB_UNKNOWN_8811
    (0x9804, 0x1f), // PC_MODE_CNTL
    (0x8101, 0), // GRAS_LRZ_PS_INPUT_CNTL
    (0x8109, 0), // GRAS_SAMPLE_CNTL
    (0x8110, 2), // GRAS_UNKNOWN_8110
    (0x8818, 0), // RB_UNKNOWN_8818
    (0x8819, 0), // RB_UNKNOWN_8819
    (0x881a, 0), // RB_UNKNOWN_881A
    (0x881b, 0), // RB_UNKNOWN_881B
    (0x881c, 0), // RB_UNKNOWN_881C
    (0x881d, 0), // RB_UNKNOWN_881D
    (0x881e, 0), // RB_UNKNOWN_881E
    (0x88f0, 0), // RB_UNKNOWN_88F0
    (0x9236, 0), // VPC_POINT_COORD_INVERT
    (0x9300, 0), // VPC_UNKNOWN_9300
    (0x9306, 1), // VPC_SO_DISABLE
    (0x9980, 0), // PC_RASTER_CNTL
    (0x9b07, 0), // PC_MULTIVIEW_CNTL
    (0xb183, 0), // SP_UNKNOWN_B183
    (0x8099, 0), // GRAS_SU_CONSERVATIVE_RAS_CNTL
    (0x809b, 0), // GRAS_VS_LAYER_CNTL
    (0x80a0, 2), // GRAS_SC_CNTL
    (0x80af, 0), // GRAS_UNKNOWN_80AF
    (0x9210, 0), // VPC_UNKNOWN_9210
    (0x9211, 0), // VPC_UNKNOWN_9211
    (0x9602, 0), // VPC_UNKNOWN_9602
    (0x9e72, 0), // PC_UNKNOWN_9E72
    (0xb309, 0xa2), // SP_TP_MODE_CNTL
    (0xb986, 0xfcfc), // HLSQ_CONTROL_5_REG
    (0xa007, 0), // VFD_MODE_CNTL
    (0xa008, 0), // VFD_MULTIVIEW_CNTL
];
/// after it (two of them written twice, as Gallium does)
pub const STATIC_AFTER: [(u32, u32); 7] = [
    (0x9305, 0), // VPC_SO_STREAM_CNTL
    (0x8100, 0), // GRAS_LRZ_CNTL
    (0x8898, 0), // RB_LRZ_CNTL
    (0x8870, 0), // RB_DEPTH_PLANE_CNTL
    (0x8094, 0), // GRAS_SU_DEPTH_PLANE_CNTL
    (0x8100, 0), // GRAS_LRZ_CNTL
    (0x8898, 0), // RB_LRZ_CNTL
];
/// after the vertex fetches' sizes and the border colours' addresses
pub const STATIC_TAIL: [(u32, u32); 2] = [
    (0x980a, 0), // PC_DGEN_SU_CONSERVATIVE_RAS_CNTL
    (0x8864, 0), // RB_ALPHA_CONTROL
];

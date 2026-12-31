// What a draw takes out of the buffers bound for it (draw_buffers.hpp).
//
// SPDX-License-Identifier: MIT
#include "adreno/draw_buffers.hpp"

#include <algorithm>
#include <cstring>

#include "core/command.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine::draw_buffers {

#ifdef ARCTURUS_ENGINE_RUST
Refusal fetch(const Vertices& v, VertexFetch* f) { return fetchRust(v, f); }
Refusal take(const Draw& draw, Taken* out, VertexFetch* f, uint32_t* words) { return takeRust(draw, out, f, words); }
Refusal dispatch(const Dispatch& d, DispatchTaken* out, uint32_t* words) { return dispatchRust(d, out, words); }
#else
Refusal fetch(const Vertices& v, VertexFetch* f) { return fetchCpp(v, f); }
Refusal take(const Draw& draw, Taken* out, VertexFetch* f, uint32_t* words) { return takeCpp(draw, out, f, words); }
Refusal dispatch(const Dispatch& d, DispatchTaken* out, uint32_t* words) { return dispatchCpp(d, out, words); }
#endif

namespace {

using namespace a6xx;

const Bound* boundAt(const Span<Bound>& bound, uint32_t i) { return i < bound.count && bound.at[i].at != 0 ? &bound.at[i] : nullptr; }

// gl_vert_attrib's VERT_ATTRIB_GENERIC0 (Mesa shader_enums.h): a VS input at this slot + n is [[attribute(n)]]
constexpr uint32_t kVertAttribGeneric0 = 15;

// The served MTLVertexFormats as the fetch reads them: fd6_format_table.c's vertex column (VTC/VT_ rows), the bytes one
// element takes, and whether the decoded value is a float (VFD_DECODE_INSTR.FLOAT: set unless the format is a pure
// integer one, tu_pipeline.cc:2356)
struct VertexFormatInfo {
    VertexFormat format;
    a6xx_format fmt6;
    a3xx_color_swap swap;
    uint32_t bytes;
    bool isFloat;
    const char* name;
};
const VertexFormatInfo kVertexFormats[] = {
    {VertexFormat::kUChar2, FMT6_8_8_UINT, WZYX, 2, false, "UChar2"},   // fd6_format_table.c:97
    {VertexFormat::kUChar3, FMT6_8_8_8_UINT, WZYX, 3, false, "UChar3"},   // fd6_format_table.c:124
    {VertexFormat::kUChar4, FMT6_8_8_8_8_UINT, WZYX, 4, false, "UChar4"},   // fd6_format_table.c:169
    {VertexFormat::kChar2, FMT6_8_8_SINT, WZYX, 2, false, "Char2"},   // fd6_format_table.c:98
    {VertexFormat::kChar3, FMT6_8_8_8_SINT, WZYX, 3, false, "Char3"},   // fd6_format_table.c:125
    {VertexFormat::kChar4, FMT6_8_8_8_8_SINT, WZYX, 4, false, "Char4"},   // fd6_format_table.c:170
    {VertexFormat::kUChar2Normalized, FMT6_8_8_UNORM, WZYX, 2, true, "UChar2Normalized"},   // fd6_format_table.c:95
    {VertexFormat::kUChar3Normalized, FMT6_8_8_8_UNORM, WZYX, 3, true, "UChar3Normalized"},   // fd6_format_table.c:122
    {VertexFormat::kUChar4Normalized, FMT6_8_8_8_8_UNORM, WZYX, 4, true, "UChar4Normalized"},   // fd6_format_table.c:163
    {VertexFormat::kChar2Normalized, FMT6_8_8_SNORM, WZYX, 2, true, "Char2Normalized"},   // fd6_format_table.c:96
    {VertexFormat::kChar3Normalized, FMT6_8_8_8_SNORM, WZYX, 3, true, "Char3Normalized"},   // fd6_format_table.c:123
    {VertexFormat::kChar4Normalized, FMT6_8_8_8_8_SNORM, WZYX, 4, true, "Char4Normalized"},   // fd6_format_table.c:167
    {VertexFormat::kUShort2, FMT6_16_16_UINT, WZYX, 4, false, "UShort2"},   // fd6_format_table.c:151
    {VertexFormat::kUShort3, FMT6_16_16_16_UINT, WZYX, 6, false, "UShort3"},   // fd6_format_table.c:232
    {VertexFormat::kUShort4, FMT6_16_16_16_16_UINT, WZYX, 8, false, "UShort4"},   // fd6_format_table.c:243
    {VertexFormat::kShort2, FMT6_16_16_SINT, WZYX, 4, false, "Short2"},   // fd6_format_table.c:152
    {VertexFormat::kShort3, FMT6_16_16_16_SINT, WZYX, 6, false, "Short3"},   // fd6_format_table.c:233
    {VertexFormat::kShort4, FMT6_16_16_16_16_SINT, WZYX, 8, false, "Short4"},   // fd6_format_table.c:245
    {VertexFormat::kUShort2Normalized, FMT6_16_16_UNORM, WZYX, 4, true, "UShort2Normalized"},   // fd6_format_table.c:149
    {VertexFormat::kUShort3Normalized, FMT6_16_16_16_UNORM, WZYX, 6, true, "UShort3Normalized"},   // fd6_format_table.c:230
    {VertexFormat::kUShort4Normalized, FMT6_16_16_16_16_UNORM, WZYX, 8, true, "UShort4Normalized"},   // fd6_format_table.c:239
    {VertexFormat::kShort2Normalized, FMT6_16_16_SNORM, WZYX, 4, true, "Short2Normalized"},   // fd6_format_table.c:150
    {VertexFormat::kShort3Normalized, FMT6_16_16_16_SNORM, WZYX, 6, true, "Short3Normalized"},   // fd6_format_table.c:231
    {VertexFormat::kShort4Normalized, FMT6_16_16_16_16_SNORM, WZYX, 8, true, "Short4Normalized"},   // fd6_format_table.c:241
    {VertexFormat::kHalf2, FMT6_16_16_FLOAT, WZYX, 4, true, "Half2"},   // fd6_format_table.c:155
    {VertexFormat::kHalf3, FMT6_16_16_16_FLOAT, WZYX, 6, true, "Half3"},   // fd6_format_table.c:236
    {VertexFormat::kHalf4, FMT6_16_16_16_16_FLOAT, WZYX, 8, true, "Half4"},   // fd6_format_table.c:249
    {VertexFormat::kFloat, FMT6_32_FLOAT, WZYX, 4, true, "Float"},   // fd6_format_table.c:136
    {VertexFormat::kFloat2, FMT6_32_32_FLOAT, WZYX, 8, true, "Float2"},   // fd6_format_table.c:258
    {VertexFormat::kFloat3, FMT6_32_32_32_FLOAT, WZYX, 12, true, "Float3"},   // fd6_format_table.c:272
    {VertexFormat::kFloat4, FMT6_32_32_32_32_FLOAT, WZYX, 16, true, "Float4"},   // fd6_format_table.c:284
    {VertexFormat::kInt, FMT6_32_SINT, WZYX, 4, false, "Int"},   // fd6_format_table.c:133
    {VertexFormat::kInt2, FMT6_32_32_SINT, WZYX, 8, false, "Int2"},   // fd6_format_table.c:255
    {VertexFormat::kInt3, FMT6_32_32_32_SINT, WZYX, 12, false, "Int3"},   // fd6_format_table.c:269
    {VertexFormat::kInt4, FMT6_32_32_32_32_SINT, WZYX, 16, false, "Int4"},   // fd6_format_table.c:280
    {VertexFormat::kUInt, FMT6_32_UINT, WZYX, 4, false, "UInt"},   // fd6_format_table.c:132
    {VertexFormat::kUInt2, FMT6_32_32_UINT, WZYX, 8, false, "UInt2"},   // fd6_format_table.c:254
    {VertexFormat::kUInt3, FMT6_32_32_32_UINT, WZYX, 12, false, "UInt3"},   // fd6_format_table.c:268
    {VertexFormat::kUInt4, FMT6_32_32_32_32_UINT, WZYX, 16, false, "UInt4"},   // fd6_format_table.c:278
    {VertexFormat::kInt1010102Normalized, FMT6_10_10_10_2_SNORM, WZYX, 4, true, "Int1010102Normalized"},   // fd6_format_table.c:205
    {VertexFormat::kUInt1010102Normalized, FMT6_10_10_10_2_UNORM, WZYX, 4, true, "UInt1010102Normalized"},   // fd6_format_table.c:202
    {VertexFormat::kUChar4Normalized_BGRA, FMT6_8_8_8_8_UNORM, WXYZ, 4, true, "UChar4Normalized_BGRA"},   // fd6_format_table.c:174
    {VertexFormat::kUChar, FMT6_8_UINT, WZYX, 1, false, "UChar"},   // fd6_format_table.c:46
    {VertexFormat::kChar, FMT6_8_SINT, WZYX, 1, false, "Char"},   // fd6_format_table.c:47
    {VertexFormat::kUCharNormalized, FMT6_8_UNORM, WZYX, 1, true, "UCharNormalized"},   // fd6_format_table.c:44
    {VertexFormat::kCharNormalized, FMT6_8_SNORM, WZYX, 1, true, "CharNormalized"},   // fd6_format_table.c:45
    {VertexFormat::kUShort, FMT6_16_UINT, WZYX, 2, false, "UShort"},   // fd6_format_table.c:72
    {VertexFormat::kShort, FMT6_16_SINT, WZYX, 2, false, "Short"},   // fd6_format_table.c:73
    {VertexFormat::kUShortNormalized, FMT6_16_UNORM, WZYX, 2, true, "UShortNormalized"},   // fd6_format_table.c:70
    {VertexFormat::kShortNormalized, FMT6_16_SNORM, WZYX, 2, true, "ShortNormalized"},   // fd6_format_table.c:71
    {VertexFormat::kHalf, FMT6_16_FLOAT, WZYX, 2, true, "Half"},   // fd6_format_table.c:76
    {VertexFormat::kFloatRG11B10, FMT6_11_11_10_FLOAT, WZYX, 4, true, "FloatRG11B10"},   // fd6_format_table.c:216
};
const VertexFormatInfo* vertexFormatInfo(VertexFormat f) {
    for (const VertexFormatInfo& i : kVertexFormats) {
        if (i.format == f) return &i;
    }
    return nullptr;
}

// A stage's pushed constant ranges, as the GPU reads them: from the buffer; copied into the draw's table first where the
// address is no multiple of 16; or their words themselves. CP_LOAD_STATE6 reads an indirect source from the address rounded
// down to 16 bytes (probe 9o4: bound at 4, 8 or 120 the consts held the 4, 8 or 8 bytes before the colour; at 16 the colour),
// while Metal binds a constant buffer at any multiple of 4 and CoreAnimation binds its uniforms at multiples of 8. This
// processor reads such a range only where the table has no room: the buffers are write-combined for it, and copying
// CoreAnimation's uniforms so took 50-160 us a draw on the phone, most of a draw's encoding.
//
// The range is ir3's, in whole vec4 and padded -- a 16-byte float4 is pushed as 64 bytes -- so the read must stay inside the
// bound object's pages, not inside the length bound; it must land inside the stage's constlen.
struct Room {
    uint32_t* words;
    uint32_t left, copiesAt, copiesEnd;

    uint32_t* take(uint32_t count) {
        if (count > left) return nullptr;
        uint32_t* at = words;
        words += count, left -= count;
        return at;
    }
};
// COUNT words from byte AT of B, zeros past what is bound of it. (By memcpy: another thread may be writing them.)
void read(const Bound& b, uint64_t at, uint32_t count, uint32_t* out) {
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t byte = at + 4ull * i;
        if (byte + 4 <= b.length) memcpy(&out[i], b.bytes + byte, 4);
        else out[i] = 0;
    }
}

Refusal ranges(const Stage& s, Room* room, Range* out, uint32_t* made) {
    *made = 0;
    for (size_t i = 0; i < s.ranges.count; i++) {
        const KernelUboRange& r = s.ranges.at[i];
        const uint32_t units = r.sizeDwords / 4;
        Range& p = out[i];
        p = Range{0, {}, r.offsetVec4, units};
        const bool whole = r.sizeDwords != 0 && r.sizeDwords % 4 == 0;
        const bool fits = uint64_t(r.offsetVec4) + units <= s.constants;
        // the constant data's range (a module's constant table, kernel.hpp: constantDataUbo): its words direct, from
        // the program's own, past their end zeros (ir3 pushes whole vec4, the table need not fill the last). A kernel's
        // bases the same way, from where the dispatch laid them out
        const bool data = s.dataUbo != 0 && r.block == s.dataUbo - 1;
        if (data || (s.basesUbo != 0 && r.block == s.basesUbo - 1)) {
            const Span<uint32_t>& own = data ? s.words : s.bases;
            const uint64_t first = data ? s.dataAt / 4 : 0, count = data ? s.dataBytes / 4 : own.count;
            if (!whole) return {Refusal::kNotVec4, 0, {r.sizeDwords}};
            if (!fits) return {Refusal::kDataPastConstants, 0, {r.offsetVec4}};
            uint32_t* to = room->take(r.sizeDwords);
            if (to == nullptr) return {Refusal::kTooManyWords};
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t word = uint64_t(r.startDword) + d, at = first + word;
                to[d] = word < count && at < own.count ? own.at[at] : 0;
            }
            p.words = {to, r.sizeDwords};
            continue;
        }
        const Bound* b = boundAt(s.bound, r.block);
        if (b == nullptr) return {Refusal::kNoConstants, 0, {r.block}};
        if (b->offset % 4 != 0 || b->offset > b->length) return {Refusal::kNotWhole, 0, {r.block, b->offset}};
        if (!whole) return {Refusal::kNotVec4, 0, {r.sizeDwords}};
        if (!fits) return {Refusal::kPastConstants, 0, {r.block, r.offsetVec4}};
        const uint64_t start = 4ull * r.startDword, bytes = 4ull * r.sizeDwords, mapped = b->mapped - std::min(b->mapped, b->offset);
        const bool past = start + bytes > mapped;
        // ir3's range is padded to whole vec4 and past them: tri_cflat reads 16 bytes and the range is 64. Where it runs off the
        // object's pages the command processor would read past them, so this processor loads it instead: the bound bytes the
        // range covers -- all a stage may read, by Metal's rules -- and zeros for the padding. iOS 27's window server binds
        // 48 bytes at the last 48 of a page for a draw whose range is 64 (A2Xghfc), every time the lock screen is swiped.
        if (past && b->bytes == nullptr) return {Refusal::kUnmapped, 0, {bytes, start, r.block, b->length - b->offset, mapped}};
        const uint64_t from = b->at + b->offset + start;
        if (!past && from % 16 == 0) {
            p.from = from;
            continue;
        }
        if (!past && uint64_t(room->copiesAt) + units * 16ull <= room->copiesEnd) {
            p.from = from;
            p.copyAt = room->copiesAt;
            room->copiesAt += units * 16;
            continue;
        }
        if (b->bytes == nullptr) return {Refusal::kNoRoomToCopy};
        uint32_t* to = room->take(r.sizeDwords);
        if (to == nullptr) return {Refusal::kTooManyWords};
        read(*b, b->offset + start, r.sizeDwords, to);
        p.words = {to, r.sizeDwords};
    }
    *made = uint32_t(s.ranges.count);
    return {};
}

// The UBO descriptors a stage's ldc reads through: one per UBO ir3 counts (num_ubos, the highest constant buffer index
// it addresses plus one; the AIR front end numbers UBOs by Metal's [[buffer(n)]]), the bound buffer past its offset and
// its length in vec4, as fd6_emit_ubos writes them (fd6_const.cc:284-295). ir3 counts num_ubos as one past the highest
// block an ldc still reads (track_ubo_use, ir3_nir_analyze_ubo_ranges.c:252-263), so that one must be bound; an index
// below it may be one no ldc reads (QuartzCore's path_blit_vert_lph reads 1 and 2 and leaves 0 unbound), and an
// unbound one there gets a descriptor of size 0, which the ldc's bound check turns into zeros, rather than whatever
// the block held. A buffer's offset is any multiple of 4, Metal's rule on iOS: probe 9o2 measured the ldc reading from
// the descriptor's address as given at offsets 4, 8 and 120, not rounded to a vec4.
Refusal ubos(const Stage& s, uint32_t* out, uint32_t* made) {
    *made = 0;
    for (uint32_t u = 0; u < s.ubos; u++) {
        uint32_t* d = out + 2 * u;
        if (s.dataUbo != 0 && u == s.dataUbo - 1) {
            // the constant data, where the program's words were uploaded (they carry it at constantDataOffset)
            uboDescriptor(s.program + s.dataAt, uint32_t((uint64_t(s.dataBytes) + 15) / 16), d);
            continue;
        }
        if (s.basesUbo != 0 && u == s.basesUbo - 1) {
            d[0] = d[1] = 0;   // (in the ranges, and nowhere in memory)
            continue;
        }
        const Bound* b = boundAt(s.bound, u);
        if (b == nullptr) {
            if (u + 1 == s.ubos) return {Refusal::kNoUbo, 0, {u}};
            d[0] = d[1] = 0;
            continue;
        }
        if (b->offset % 4 != 0 || b->offset > b->length) return {Refusal::kNotWhole, 0, {u, b->offset}};
        uboDescriptor(b->at + b->offset, uint32_t(std::min<uint64_t>((b->length - b->offset + 15) / 16, kUboMaxVec4)), d);
    }
    *made = 2 * s.ubos;
    return {};
}

// The 3D pipeline's IBO table: ONE for every graphics stage (SP_IBO, loaded into SB6_IBO; turnip loads "one packet for
// all graphics stages", tu_pipeline.cc:180-185), so a device buffer the VS and the FS both address at a Metal index must
// be the same binding in both. Each slot below the stages' SSBO counts is a buffer view over the bound buffer past its
// offset (compute's bufferIbo, 32-bit elements), zeros where nothing is bound.
Refusal stored(const Draw& draw, Taken* out) {
    const Bound* chosen[kMaxVertexBuffers] = {};
    out->stored = 0;
    for (uint32_t which = 0; which < 2; which++) {
        const Stage& s = which ? draw.fs : draw.vs;
        // the FS was compiled with its [[buffer(n)]] at slot FS_STORED_FROM + n (Program::fsIboBase): the slots under it are
        // the VS's, and its own index is the slot less the base
        const uint32_t from = which ? draw.fsStoredFrom : 0;
        for (uint32_t i = from; i < s.stored; i++) {
            const Bound* b = boundAt(s.bound, i - from);
            out->stored = std::max(out->stored, i + 1);
            if (b == nullptr) {
                if (chosen[i] == nullptr) std::memset(out->descriptors[i], 0, sizeof out->descriptors[i]);
                continue;
            }
            if (b->offset % 4 != 0 || b->offset >= b->length) return {Refusal::kNotWhole, which, {i - from, b->offset}};
            if (const Bound* c = chosen[i]; c != nullptr) {
                if (c->at != b->at || c->offset != b->offset || c->length != b->length) return {Refusal::kTwoTables, 0, {i}};
                continue;
            }
            chosen[i] = b;
            const uint64_t elements = (b->length - b->offset) / 4;
            if (elements >= (1ull << 30)) return {Refusal::kLong, which, {i - from}};
            const TexConst d = bufferIbo(b->at + b->offset, uint32_t(elements));
            memcpy(out->descriptors[i], d.dword, sizeof d.dword);
        }
    }
    return {};
}

}  // namespace

// What the vertex fetch registers get: decode entry n per [[attribute(n)]] up to the highest one the VS reads (holes
// zero, as turnip writes them), fetch entry b per Metal buffer index used.
Refusal fetchCpp(const Vertices& v, VertexFetch* f) {
    std::memset(f->decode, 0, f->count * sizeof(f->decode[0]));
    std::memset(f->stepRate, 0, f->count * sizeof(f->stepRate[0]));
    std::memset(f->dest, 0, f->count * sizeof(f->dest[0]));
    f->count = 0;
    f->usedMask = 0;
    const bool indexed = (v.is & Vertices::kIndexed) != 0, indirect = (v.is & Vertices::kIndirect) != 0;
    for (size_t i = 0; i < v.inputs.count; i++) {
        const StageInput& in = v.inputs.at[i];
        if (in.sysval || in.regid == kRegidNone) continue;
        if (in.slot < kVertAttribGeneric0 || in.slot - kVertAttribGeneric0 >= kMaxVertexAttributes) return {Refusal::kNotAnAttribute, 0, {in.slot}};
        const uint32_t loc = in.slot - kVertAttribGeneric0;
        const VertexAttribute& a = v.how->attributes[loc];
        if (a.format == VertexFormat::kInvalid) return {Refusal::kNotDescribed, 0, {loc}};
        const VertexFormatInfo* fi = vertexFormatInfo(a.format);
        if (fi == nullptr) return {Refusal::kFormat, 0, {loc, uint32_t(a.format)}};
        if (a.bufferIndex >= kMaxVertexBuffers) return {Refusal::kFarBuffer, 0, {loc, a.bufferIndex}};
        if (a.offset > 0xfff) return {Refusal::kFarOffset, 0, {loc, a.offset}};   // (VFD_DECODE_INSTR.OFFSET holds 12 bits)
        const VertexLayout& l = v.how->layouts[a.bufferIndex];
        const bool perInstance = l.step == VertexStep::kPerInstance;
        // (a constant one: every vertex reads the buffer's first element, a stride of 0 to the fetch whatever the layout's is)
        const bool constant = l.step == VertexStep::kConstant;
        if (l.step != VertexStep::kPerVertex && !perInstance && !constant) return {Refusal::kStep, 0, {a.bufferIndex, uint32_t(l.step)}};
        if (perInstance && l.stepRate == 0) return {Refusal::kNoRate, 0, {a.bufferIndex}};
        const uint32_t stride = constant ? 0 : l.stride;
        if (!constant && (stride == 0 || stride > 0xfff)) return {Refusal::kStride, 0, {a.bufferIndex, l.stride}};
        const Bound* b = boundAt(v.bound, a.bufferIndex);
        if (b == nullptr) return {Refusal::kNoVertices, 0, {a.bufferIndex, loc}};
        if (b->offset > b->length) return {Refusal::kPastEnd, 0, {a.bufferIndex, b->offset}};
        const uint64_t bytes = b->length - b->offset;
        // the last element the draw fetches: for a per-instance attribute baseInstance + (instanceCount - 1) / stepRate
        // (VFD_INSTANCE_START_OFFSET is added after the divisor, as Vulkan's firstInstance is); for a per-vertex
        // one the last vertex, which an indexed draw names only in its index buffer -- there the check is the GPU's own
        // (VFD_FETCH_SIZE bounds the fetch: an index past it reads zeros, robust-buffer style, not what follows)
        // (an indirect draw's counts are the GPU's to read: every attribute is bounded by the fetch size alone, as above)
        if (constant || !(indirect || (indexed && !perInstance))) {
            const uint64_t last = perInstance ? uint64_t(v.firstInstance) + (v.instances == 0 ? 0 : v.instances - 1) / l.stepRate
                                              : uint64_t(v.first) + (v.count == 0 ? 0 : v.count - 1);
            const uint64_t need = last * stride + a.offset + fi->bytes;
            if (need > bytes && constant) return {Refusal::kSharedShort, 0, {loc, need, a.bufferIndex, bytes}};
            if (need > bytes) return {Refusal::kShort, 0, {loc, need, a.bufferIndex, bytes, last, perInstance}};
        }
        // per instance: INSTANCED and the divisor in VFD_DECODE_STEP_RATE (tu6_emit_vertex_input, tu_pipeline.cc:2345-2354);
        // per vertex: turnip's divisor 0, unread when not INSTANCED (fd6 writes 1, fd6_context.cc:97-98)
        f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
        f->stepRate[loc] = perInstance ? l.stepRate : 0;
        f->dest[loc] = vfdDestCntlInstr(in.compmask, in.regid);
        f->count = std::max(f->count, loc + 1);
        f->usedMask |= 1u << a.bufferIndex;
        f->base[a.bufferIndex] = b->at + b->offset;
        f->size[a.bufferIndex] = uint32_t(std::min<uint64_t>(bytes, 0xffffffffu));
        f->stride[a.bufferIndex] = stride;
    }
    // the unused decode entries below the count: VFD_DEST_CNTL_INSTR writes no register (turnip :1606-1610)
    for (uint32_t loc = 0; loc < f->count; loc++) {
        if (f->decode[loc] == 0) f->dest[loc] = vfdDestCntlInstr(0, kRegidNone);
    }
    return {};
}

Refusal takeCpp(const Draw& draw, Taken* out, VertexFetch* f, uint32_t* words) {
    const Stage* const stages[2] = {&draw.vs, &draw.fs};
    const auto of = [](uint32_t which, Refusal r) { return r.stage = which, r; };
    for (uint32_t i = 0; i < 2; i++) {
        const Stage& s = *stages[i];
        if (s.ubos > kMaxVertexBuffers || s.stored > kMaxVertexBuffers || s.ranges.count > kMaxUboRanges) {
            return {Refusal::kTooManyBuffers, i, {s.ubos, s.stored}};
        }
    }
    Room room{words, kWords, draw.copiesAt, draw.copiesEnd};
    for (uint32_t i = 0; i < 2; i++) {
        if (const Refusal r = ranges(*stages[i], &room, out->ranges[i], &out->rangeCount[i]); r.what != Refusal::kNone) return of(i, r);
    }
    if (const Refusal r = fetchCpp(draw.vertices, f); r.what != Refusal::kNone) return r;
    for (uint32_t i = 0; i < 2; i++) {
        if (const Refusal r = ubos(*stages[i], out->ubos[i], &out->uboWords[i]); r.what != Refusal::kNone) return of(i, r);
    }
    return stored(draw, out);
}

Refusal dispatchCpp(const Dispatch& d, DispatchTaken* out, uint32_t* words) {
    const Stage& s = d.kernel;
    if (s.ubos > kMaxVertexBuffers || s.stored > kMaxVertexBuffers || s.ranges.count > kMaxUboRanges) return {Refusal::kTooManyBuffers, 0, {s.ubos, s.stored}};
    Room room{words, kWords, 0, 0};
    if (const Refusal r = ranges(s, &room, out->ranges, &out->rangeCount); r.what != Refusal::kNone) return r;
    // (read with an ldc instead, a base would come from a descriptor that names nothing: 0, the first argument's bytes)
    auto isBases = [&](const KernelUboRange& r) { return r.block == s.basesUbo - 1; };
    if (s.basesUbo != 0 && std::none_of(s.ranges.at, s.ranges.at + s.ranges.count, isBases)) return {Refusal::kNoBases};
    if (const Refusal r = ubos(s, out->ubos, &out->uboWords); r.what != Refusal::kNone) return r;
    for (uint32_t i = 0; i < s.stored; i++) {
        const Bound* b = boundAt(s.bound, i);
        TexConst to;
        if (b != nullptr) {
            if (b->offset % 4 != 0 || b->offset > b->length) return {Refusal::kNotWhole, 0, {i, b->offset}};
            uint64_t bytes = b->length - b->offset;
            if (i < d.declared.count) {
                const uint32_t covers = d.declared.at[i].sizeBytes;
                if (bytes < covers) return {Refusal::kStoredShort, 0, {i, covers, bytes}};
                bytes = covers;
            }
            if (bytes / 4 >= 1ull << 30) return {Refusal::kLong, 0, {i}};
            to = bufferIbo(b->at + b->offset, uint32_t(bytes / 4));
        } else if ((d.undeclared >> i & 1) != 0) {
            // compute_average_luma has its constants at [[buffer(0)]], its result at 2 and nothing at 1: refused for that, its
            // dispatch was dropped, and the glass went without the average of what is behind it
            to = bufferIbo(d.hole, 1);
        } else {
            return {Refusal::kNoStored, 0, {i}};
        }
        memcpy(out->descriptors[i], to.dword, sizeof to.dword);
    }
    out->stored = s.stored;
    return {};
}

Span<Bound> boundOf(const Bindings& b, Bound* to) {
    const size_t count = std::min<size_t>(b.buffers.size(), kMaxVertexBuffers);
    for (size_t i = 0; i < count; i++) {
        const Binding& x = b.buffers[i];
        if (x.buffer == nullptr) {
            to[i].at = 0;
            continue;
        }
        to[i] = {x.buffer->gpuAddress(), x.offset, x.buffer->length(), static_cast<const uint8_t*>(x.buffer->contents()), x.buffer->bo().size()};
    }
    return {to, count};
}

Stage constantsOf(const Kernel& k, uint64_t program, Span<Bound> bound) {
    Stage c;
    c.bound = bound;
    c.ranges = {k.uboRanges, std::min(k.numUboRanges, kMaxUboRanges)};
    c.words = {k.words, k.numWords};
    c.program = program;
    c.constants = k.constlen, c.ubos = k.numUbos, c.stored = k.numSsbos;
    c.dataUbo = k.constantDataUbo, c.dataAt = k.constantDataOffset, c.dataBytes = k.constantDataSize;
    return c;
}

Dispatch dispatchOf(const Kernel& k, uint64_t program, Span<Bound> bound, uint64_t hole) {
    Dispatch d;
    d.kernel = constantsOf(k, program, bound);
    if (k.numBufs != 0) d.kernel.stored = k.numBufs;
    d.declared = {k.bufs, k.numBufs};
    d.hole = hole, d.undeclared = k.numBufs != 0 ? 0 : k.ssboUndeclared;
    return d;
}

std::string words(const Refusal& r, const char* stage, uint32_t constants) {
    using refusal::n;
    const std::string of(stage), first = n(r.n[0]), second = n(r.n[1]);
    const std::string attribute = of + ": [[attribute(" + first + ")]]", bound = "; " + n(r.n[3]) + " are bound";
    switch (Refusal::What(r.what)) {
        case Refusal::kNone: break;
        case Refusal::kDataPastConstants: return of + ": its own data's range at vec4 " + first + " runs past its constlen of " + n(constants);
        case Refusal::kNoConstants: return of + ": no buffer bound at index " + first + " (its constant buffer)";
        case Refusal::kNotWhole: return of + ": buffer " + first + ": offset " + second + " is not a multiple of 4 inside it";
        case Refusal::kNotVec4: return of + ": a constant range of " + first + " dwords, not a whole number of vec4";
        case Refusal::kPastConstants: return of + ": constant buffer " + first + "'s range at vec4 " + second + " runs past its constlen of " + n(constants);
        case Refusal::kUnmapped:
            return of + " reads " + first + " bytes at " + second + " of constant buffer " + n(r.n[2]) + bound + " and " + n(r.n[4]) +
                   " mapped behind the offset, and nothing maps them here to load from";
        case Refusal::kNoRoomToCopy:
            return of + ": a constant buffer is bound at an address the CP cannot load from (not a multiple of 16), the table has no room to copy it to, "
                        "and it is mapped nowhere to copy from";
        case Refusal::kTooManyWords: return of + ": its constant ranges hold more than the pipeline's " + n(a6xx::kMaxConstPipeline) + " vec4 together";
        case Refusal::kTooManyBuffers: return of + " indexes " + first + " constant and " + second + " device buffers: Metal's buffer table has " + n(kMaxVertexBuffers);
        case Refusal::kNotAnAttribute: return of + ": an input at slot " + first + " that is not a [[stage_in]] attribute";
        case Refusal::kNotDescribed: return of + " reads [[attribute(" + first + ")]], which the vertex descriptor does not describe";
        case Refusal::kFormat: return attribute + " is MTLVertexFormat " + second + ": the vertex fetch reads no such format";
        case Refusal::kFarBuffer: return attribute + " is fetched from buffer " + second + ": the layouts are 0 to 30";
        case Refusal::kFarOffset: return attribute + " at offset " + second + ": VFD_DECODE_INSTR.OFFSET holds 12 bits";
        case Refusal::kStep: return of + ": buffer " + first + " steps by function " + second + ": constant (0), per vertex (1) and per instance (2) are served";
        case Refusal::kNoRate: return of + ": buffer " + first + " steps per instance at a rate of 0: Metal's step rate is 1 or more";
        case Refusal::kStride: return of + ": buffer " + first + "'s stride of " + second + ": 1 to 4095 bytes (VFD_FETCH_STRIDE holds 12 bits)";
        case Refusal::kNoVertices: return of + ": no buffer bound at index " + first + " (the vertex buffer of [[attribute(" + second + ")]])";
        case Refusal::kPastEnd: return of + ": buffer " + first + ": offset " + second + " lies past its end";
        case Refusal::kSharedShort: return attribute + ", the same for every vertex, ends at byte " + second + " of buffer " + n(r.n[2]) + bound;
        case Refusal::kShort:
            return attribute + " of " + (r.n[5] != 0 ? "instance step " : "vertex ") + n(r.n[4]) + " ends at byte " + second + " of buffer " + n(r.n[2]) + bound;
        case Refusal::kNoUbo: return of + ": no buffer bound at index " + first + " (a constant buffer it indexes)";
        case Refusal::kTwoTables:
            return "the vertex and fragment stages bind different device buffers at table slot " + first + ": the 3D pipeline has one IBO table for both";
        case Refusal::kLong: return "buffer " + first + " is longer than a descriptor counts";
        case Refusal::kNoBases: return of + ": ir3 did not push its threadgroup arguments' bases into its constants";
        case Refusal::kNoStored: return of + ": no buffer bound at index " + first;
        case Refusal::kStoredShort: return of + " declares buffer " + first + " as " + second + " bytes; " + n(r.n[2]) + " are bound";
    }
    return of + " cannot be given its buffers";
}

}  // namespace arcturus::engine::draw_buffers

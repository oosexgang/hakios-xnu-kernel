#include "core/compute.hpp"

#include <algorithm>
#include <cstring>

#include "adreno/a6xx.hpp"
#include "adreno/dispatch_packets.hpp"
#include "core/command.hpp"
#include "core/recorder.hpp"
#include "core/texture.hpp"
#include "core/command_render.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine {

namespace compute {

namespace {

using namespace a6xx;
using dispatch_packets::Dispatch, dispatch_packets::Range, dispatch_packets::Shader;
using refusal::n;
using refusal::refuse;

const char* elementName(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

std::string dimName(const KernelTexture& t) {
    const char* d = t.dim == kTexDim1D ? "1D" : t.dim == kTexDim2D ? "2D" : t.dim == kTexDim3D ? "3D" : t.dim == kTexDimCube ? "a cube" : t.dim == kTexDimMS ? "2D multisample" : "an unknown dimension";
    return std::string(d) + (t.isArray ? " array" : "");
}

}  // namespace

bool encode(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], const uint32_t local[3],
            const std::vector<Binding>& buffers, const uint32_t* immediates, uint64_t program, uint64_t table,
            uint8_t* tableCpu, std::string* why, const Options& o) {
    Bindings b;
    b.buffers = buffers;
    return encode(stream, k, groups, local, b, immediates, program, table, tableCpu, why, o);
}

namespace {
constexpr uint32_t when(bool on, uint32_t bits) { return on ? bits : 0u; }

// A dispatch as numbers and all they name, kept for the thread's next with its memory. WORDS is what RANGES of words have,
// one after another.
struct Scratch {
    std::vector<uint32_t> ubos, imm, words;
    std::vector<Range> ranges;
    Dispatch dispatch;
};

// A dispatch checked and made into numbers, SCRATCH.dispatch: direct (GROUPS) or indirect (the counts at INDIRECT, GROUPS then
// zeros)
bool prepare(Scratch& scratch, const Kernel& k, const uint32_t groups[3], uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
             const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    std::vector<uint32_t>&ubos = scratch.ubos, &imm = scratch.imm, &words = scratch.words;
    std::vector<Range>& ranges = scratch.ranges;
    Dispatch& d = scratch.dispatch;
    ubos.clear(), words.clear(), ranges.clear();
    static const char* const axis = "xyz";
    const std::vector<Binding>& buffers = bindings.buffers;
    // --- the grid ---
    uint64_t threads = 1;
    for (int i = 0; i < 3; i++) {
        if (indirect == 0 && groups[i] == 0) {
            return refuse(why, std::string("a grid of 0 work groups along ") + axis[i]);
        }
        if (local[i] == 0 || local[i] > kMaxLocalThreads) {
            return refuse(why, std::string("a threadgroup of ") + n(local[i]) + " along " + axis[i] + ": 1 to " + n(kMaxLocalThreads));
        }
        // (HLSQ_CS_NDRANGE holds the grid in threads, 32 bits an axis: a larger one ran as what was left of it)
        if (uint64_t(groups[i]) * local[i] > UINT32_MAX) {
            return refuse(why, "a grid of " + n(uint64_t(groups[i]) * local[i]) + " threads along " + axis[i] + ": the GPU counts to " + n(UINT32_MAX));
        }
        threads *= local[i];
    }
    if (threads > kMaxLocalThreads) {
        return refuse(why, "a threadgroup of " + n(threads) + " threads: the GPU runs at most " + n(kMaxLocalThreads));
    }
    if (!k.localSizeVariable) {
        for (int i = 0; i < 3; i++) {
            if (local[i] != k.localSize[i]) {
                return refuse(why, std::string(k.name) + " fixes its threadgroup at " + n(k.localSize[0]) + "x" + n(k.localSize[1]) + "x" +
                                       n(k.localSize[2]) + ", not " + n(local[0]) + "x" + n(local[1]) + "x" + n(local[2]));
            }
        }
    }
    // --- the program ---
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, std::string(k.name) + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.constlen > 256) {
        return refuse(why, std::string(k.name) + " wants " + n(k.constlen) + " vec4 of constants: compute has 256 on this GPU");
    }
    // private memory: the queue's (CommandBuffer::dispatch binds it), as large as the kernel's fibers want and in the
    // layout it was compiled for -- a smaller one would have one fiber's spills land in the next one's
    const PrivateMemory& pm = bindings.privateMemory;
    if (k.pvtmemSize != 0 && (pm.address == 0 || pm.perFiber < k.pvtmemSize || pm.perWave != k.pvtmemPerWave || pm.address % 32 != 0)) {
        return refuse(why, std::string(k.name) + " wants " + n(k.pvtmemSize) + " bytes of private memory a fiber" + (k.pvtmemPerWave ? " laid out a wave" : "") +
                               ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
    }
    const uint32_t shared = std::max(k.sharedSize, bindings.sharedBytes);
    if (shared > kMaxSharedBytes) {
        return refuse(why, std::string(k.name) + " with " + n(shared) + " bytes of threadgroup memory: a group has " + n(kMaxSharedBytes) + " on this GPU");
    }
    if (k.numSamp > 255) {
        // SP_CS_CONFIG.NTEX is 8 bits (a6xx.hpp: A6XX_SP_CS_CONFIG_NTEX__MASK) and field() masks silently
        return refuse(why, std::string(k.name) + ": numSamp " + n(k.numSamp) + " does not fit SP_CS_CONFIG.NTEX's 8 bits (255 at most)");
    }
    // an indexed `constant` load ir3 kept as an ldc reads UBO descriptor n, Metal's [[buffer(n)]]: one per UBO ir3 counts,
    // the bound buffer past its offset and its length in vec4 (fd6_emit_ubos, fd6_const.cc:266-296), each bound and
    // starting on a vec4 -- the ldc would otherwise read a descriptor nobody wrote
    if (k.numUbos > 31) {
        return refuse(why, std::string(k.name) + " indexes " + n(k.numUbos) + " constant buffers: Metal's buffer table has 31");
    }
    for (uint32_t u = 0; u < k.numUbos; u++) {
        if (bindings.threadgroupBasesUbo != 0 && u == bindings.threadgroupBasesUbo - 1) {
            // the threadgroup bases: pushed into the constants below (the range must be there), no buffer behind them
            ubos.push_back(0);
            ubos.push_back(0);
            continue;
        }
        if (k.constantDataUbo != 0 && u == k.constantDataUbo - 1) {
            // the constant data (a module's constant table) where the program's words were uploaded (render.cpp's way)
            uint32_t d[2];
            uboDescriptor(program + k.constantDataOffset, (k.constantDataSize + 15) / 16, d);
            ubos.push_back(d[0]);
            ubos.push_back(d[1]);
            continue;
        }
        if (u >= buffers.size() || buffers[u].buffer == nullptr) {
            // the highest is what an ldc reads; one below it may be read by none (render.cpp: uboDescriptors)
            if (u + 1 == k.numUbos) {
                return refuse(why, std::string(k.name) + ": no buffer bound at index " + n(u) + " (a constant buffer it indexes)");
            }
            ubos.push_back(0);
            ubos.push_back(0);
            continue;
        }
        const Binding& x = buffers[u];
        // (a multiple of 4, as a draw's: render.cpp's uboDescriptors and probe 9o2)
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, std::string(k.name) + ": buffer " + n(u) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        uint32_t d[2];
        uboDescriptor(x.buffer->gpuAddress() + x.offset, uint32_t(std::min<uint64_t>((x.buffer->length() - x.offset + 15) / 16, kUboMaxVec4)), d);
        ubos.push_back(d[0]);
        ubos.push_back(d[1]);
    }
    if (k.numTextureSlots > kMaxTextureSlots || (uint64_t(k.samplerMask) >> kMaxTextureSlots) != 0) {
        return refuse(why, std::string(k.name) + " names texture or sampler indices past " + n(kMaxTextureSlots - 1) + ": the tables hold " + n(kMaxTextureSlots));
    }
    // --- the buffers: one descriptor per IBO slot, sized as the kernel declared or as the buffer is ---
    uint32_t nibo = std::max(k.numBufs, k.numIbos);
    if (nibo > kMaxIbos) {
        return refuse(why, n(nibo) + " buffer slots: the descriptor table holds " + n(kMaxIbos));
    }
    // bytes: what the program bound (its length past the offset); mapped: what the GPU can read there without a
    // fault (the object's pages past the offset; the object is whole pages, so it is never less)
    auto bound = [&](uint32_t slot, uint64_t* address, uint64_t* bytes, uint64_t* mapped = nullptr) -> bool {
        if (slot >= buffers.size() || buffers[slot].buffer == nullptr) {
            return refuse(why, std::string(k.name) + ": no buffer bound at index " + n(slot));
        }
        const Binding& b = buffers[slot];
        if (b.offset % 4 != 0 || b.offset > b.buffer->length()) {
            return refuse(why, "buffer " + n(slot) + ": offset " + n(b.offset) + " is not a multiple of 4 inside it");
        }
        *address = b.buffer->gpuAddress() + b.offset;
        *bytes = b.buffer->length() - b.offset;
        if (mapped != nullptr) *mapped = b.buffer->bo().size() - b.offset;
        return true;
    };
    // the texture at Metal index I as the kernel's instructions address it: the kernel's shape (textures[I]) against the
    // texture's; a sampled texture is read through the texture table, an image stored (and loaded) through an IBO slot
    auto boundTexture = [&](uint32_t i, const Texture** out) -> bool {
        const KernelTexture& t = k.textures[i];
        if (i >= bindings.textures.size() || bindings.textures[i] == nullptr) {
            return refuse(why, std::string(k.name) + ": no texture bound at index " + n(i));
        }
        const Texture* tex = bindings.textures[i];
        // an image is stored through storageDescriptor, which knows the 1D, 2D, array and 3D layouts (and a cube's
        // faces, but Metal has no writable cube in a kernel's signature that reaches here as one); a sampled texture is
        // read through the same descriptor a draw uses, so every type a draw takes
        const bool storable = tex->type() == TextureType::k1D || tex->type() == TextureType::k1DArray || tex->type() == TextureType::k2D ||
                              tex->type() == TextureType::k2DArray || tex->type() == TextureType::k3D;
        if (!tex->isShaped(t) || (t.kind == kTexImage && !storable)) {
            return refuse(why, std::string(k.name) + " addresses texture " + n(i) + " as " + dimName(t) + (t.kind == kTexImage ? " image" : "") +
                                   "; texture " + n(i) + " is of type " + n(uint32_t(tex->type())) +
                                   ": a kernel stores into 1D, 2D, 1D-array, 2D-array and 3D textures and samples every type, each as itself");
        }
        if (t.element != tex->info().element) {
            return refuse(why, "texture " + n(i) + " is " + tex->info().name + " (" + elementName(tex->info().element) + "); " + k.name +
                                   (t.kind == kTexImage ? " stores through it as texture2d<" : " reads it as texture2d<") + elementName(t.element) + ">");
        }
        if (t.kind == kTexImage) {
            // (a compressed texture has no rows an IBO view could name: before A7XX nothing stores or loads UBWC through
            // the IBO path, turnip's ubwc_possible, tu_image.cc:376-387)
            if (tex->compressed()) {
                return refuse(why, std::string(k.name) + " addresses texture " + n(i) + " as an image, and it is compressed: " +
                                       "an image is loaded and stored through linear rows alone on this GPU");
            }
            if (t.write && (tex->usage() & kTextureUsageWrite) == 0) {
                return refuse(why, "texture " + n(i) + " was made without shader-write usage; " + k.name + " writes it");
            }
            // (a read through a texture made without shader-read usage is served, as by Apple's driver: render.cpp,
            // where a draw samples one)
        }
        *out = tex;
        return true;
    };
    for (uint32_t slot = 0; slot < nibo; slot++) {
        TexConst d{};
        if (k.numBufs == 0 && slot < k.numSsbos && slot < 32 && (k.ssboUndeclared >> slot & 1) &&
            (slot >= buffers.size() || buffers[slot].buffer == nullptr)) {
            // a device-buffer slot nothing is bound at, under which the kernel declares no device buffer: ir3 counts
            // SSBOs up to the highest index, so an index below it may be none of them -- compute_average_luma has its constants at
            // [[buffer(0)]] and its result at [[buffer(2)]], and binds nothing at 1; refused, the dispatch was dropped
            // and the glass went without the average of what is behind it. The hole descriptor, as for an image slot
            // the kernel does not store through; Metal itself does not check.
            d = bufferIbo(table + kTableHoleAt, 1);
        } else if (k.numBufs != 0 || slot < k.numSsbos) {
            // a text kernel's @buf, or a device buffer (an SSBO) of an AIR kernel: Metal's [[buffer(slot)]]
            uint64_t address = 0, bytes = 0;
            if (!bound(slot, &address, &bytes)) {
                return false;
            }
            if (slot < k.numBufs) {
                if (bytes < k.bufs[slot].sizeBytes) {
                    return refuse(why, std::string(k.name) + " declares buffer " + n(slot) + " as " + n(k.bufs[slot].sizeBytes) + " bytes; " +
                                           n(bytes) + " are bound");
                }
                bytes = k.bufs[slot].sizeBytes;   // the descriptor covers what the kernel declared, not what lies beyond
            }
            if (bytes / 4 >= (1ull << 30)) {
                return refuse(why, "buffer " + n(slot) + " is longer than a descriptor counts");
            }
            d = bufferIbo(address, uint32_t(bytes / 4));
        } else {
            // an image slot: Metal's [[texture(i)]] declared write or read_write lands at IBO numSsbos + i (ir3_image.c:50-52).
            // An index in that range the kernel does not store through (tex_copy: in at texture 1 is sampled, out at 0 is
            // the image, and ir3 counts images up to the highest index) gets the hole descriptor: one FMT6_32_UINT element
            // over the table's own kTableHoleAt bytes, real memory nothing names (compute.hpp says why not zeros).
            uint32_t i = slot - k.numSsbos;
            if (i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].levelOf != 0) {
                // one mip level of the texture bound at levelOf - 1, which the kernel reaches at a level it computes
                // (compute_bloom_down_sample_lod): that level's own rows, or the hole past the last level -- a store
                // there is dropped and a load reads zero, as at a level the texture does not have
                const KernelTexture& t = k.textures[i];
                const uint32_t of = t.levelOf - 1u;
                const Texture* tex = of < bindings.textures.size() ? bindings.textures[of] : nullptr;
                if (tex == nullptr) {
                    return refuse(why, std::string(k.name) + ": no texture bound at index " + n(of) + " (stored through at a run-time mip level)");
                }
                if (tex->type() != TextureType::k2D || !tex->isShaped(t) || t.element != tex->info().element || tex->compressed() ||
                    (t.write && (tex->usage() & kTextureUsageWrite) == 0) || (t.read && (tex->usage() & kTextureUsageRead) == 0)) {
                    return refuse(why, std::string(k.name) + " stores into or loads from texture " + n(of) +
                                           " at a run-time mip level: a linear 2D texture of the kernel's element class, with that usage, is what that takes");
                }
                d = t.level != 0xff && t.level < tex->levels() ? tex->storageDescriptor(t.level) : bufferIbo(table + kTableHoleAt, 1);
            } else if (i < kMaxTextureSlots && k.textures[i].kind == kTexImage) {
                const Texture* tex = nullptr;
                if (!boundTexture(i, &tex)) {
                    return false;
                }
                d = tex->storageDescriptor();
            } else {
                d = bufferIbo(table + kTableHoleAt, 1);
            }
        }
        memcpy(tableCpu + kTableIbosAt + 64 * slot, d.dword, sizeof d.dword);
    }
    memset(tableCpu + kTableHoleAt, 0, 64);
    writeBorderColors(tableCpu + kTableBorderColorAt);   // the entries a sampler's BCOLOR names
    memset(tableCpu + kTableTimestampsAt, 0, 64);

    // --- the textures and samplers: the two tables, only for a kernel with sampled textures (Gallium builds the CS_TEX
    // group only when num_textures > 0, fd6_emit.cc:43-44, and leaves SP_CS_TEX_* stale otherwise) ---
    uint32_t numTex = k.numTextureSlots, numSampDesc = 0;
    if (numTex != 0) {
        memset(tableCpu + kTableTexConstAt, 0, kMaxTextureSlots * 64);   // an unaddressed slot is a zero descriptor, Gallium's dummy_view
        memset(tableCpu + kTableTexSampAt, 0, kMaxTextureSlots * 16);    // ... and dummy_sampler
        for (uint32_t t = 0; t < numTex; t++) {
            if (k.textures[t].kind != kTexSampled) continue;
            const Texture* tex = nullptr;
            if (!boundTexture(t, &tex)) {
                return false;
            }
            TexConst d = tex->sampledDescriptor();
            memcpy(tableCpu + kTableTexConstAt + 64 * t, d.dword, sizeof d.dword);
        }
        // at least one sampler descriptor whenever textures are loaded: an isaml (texture.read) names s#0 and reads no
        // sampler, and whether the TP consults TEX_SAMP for it is unverified (Mesa never leaves a bound texture without one)
        numSampDesc = 1;
        for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
            if ((k.samplerMask >> m) & 1) numSampDesc = m + 1;
        }
        for (uint32_t m = 0; m < numSampDesc; m++) {
            if (((k.samplerMask >> m) & 1) == 0) continue;
            if (m >= bindings.samplers.size() || bindings.samplers[m] == nullptr) {
                return refuse(why, std::string(k.name) + ": no sampler bound at index " + n(m));
            }
            memcpy(tableCpu + kTableTexSampAt + 16 * m, bindings.samplers[m]->words, 16);
        }
    }

    // --- the constants ---
    if (immediates == nullptr) immediates = k.immediates;
    imm.assign(immediates, immediates + k.numImmediates);
    imm.resize((imm.size() + 3) & ~size_t(3), 0);
    for (uint32_t i = 0; i < k.numBufs; i++) {
        if (k.bufs[i].constRegid != kNoConstRegid) {
            // a text kernel that reads its buffer's address out of a constant (ldg/stg): computerator patches it in here too
            uint64_t address = 0, bytes = 0;
            bound(i, &address, &bytes);
            int64_t at = int64_t(k.bufs[i].constRegid) - int64_t(k.immediatesOffsetVec4) * 4;
            if (at < 0 || uint64_t(at) + 1 >= imm.size()) {
                return refuse(why, std::string(k.name) + ": buffer " + n(i) + "'s address slot c" + n(k.bufs[i].constRegid / 4) + " is outside its constants");
            }
            imm[size_t(at)] = uint32_t(address);
            imm[size_t(at) + 1] = uint32_t(address >> 32);
        }
    }
    if (k.numwgConstRegid != kNoConstRegid) {
        int64_t at = int64_t(k.numwgConstRegid) - int64_t(k.immediatesOffsetVec4) * 4;
        if (at < 0 || uint64_t(at) + 2 >= imm.size()) {
            return refuse(why, std::string(k.name) + ": the work group count's slot is outside its constants");
        }
        for (int i = 0; i < 3; i++) imm[size_t(at) + i] = groups[i];
        if (indirect != 0 && k.numwgConstRegid % 4 != 0) {
            // the counts reach the slot by a vec4 load of the copy (below), so the slot has to be a vec4's start
            return refuse(why, std::string(k.name) + ": its work group count is at c" + n(k.numwgConstRegid / 4) + "." + "xyzw"[k.numwgConstRegid % 4] +
                                   ", not a vec4's start: an indirect dispatch loads the counts a vec4 at a time");
        }
    }
    uint32_t immUnits = uint32_t(imm.size() / 4);
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, std::string(k.name) + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + 4 > k.constlen) {
        return refuse(why, std::string(k.name) + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    // (a source off 16 bytes is loaded direct from a snapshot of the words: render.cpp's PushedRange says why)
    auto pushed = [&](const KernelUboRange& r) {   // words in the packet, zeros so far
        ranges.push_back({0, {nullptr, r.sizeDwords}, r.offsetVec4, r.sizeDwords / 4});
        words.resize(words.size() + r.sizeDwords, 0);
        return words.data() + words.size() - r.sizeDwords;
    };
    bool basesPushed = false;
    for (uint32_t i = 0; i < k.numUboRanges; i++) {
        const KernelUboRange& r = k.uboRanges[i];
        if (bindings.threadgroupBasesUbo != 0 && r.block == bindings.threadgroupBasesUbo - 1) {
            // the threadgroup arguments' bases, as the dispatch laid them out (Bindings::threadgroupBases)
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, std::string(k.name) + ": its threadgroup bases' range runs past its constlen");
            }
            uint32_t* to = pushed(r);
            for (uint32_t i = 0; i < r.sizeDwords; i++) {
                if (r.startDword + i < bindings.threadgroupBases.size()) to[i] = bindings.threadgroupBases[r.startDword + i];
            }
            basesPushed = true;
            continue;
        }
        if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) {
            // the constant data's range: its words direct, zeros past their end (render.cpp: pushedRanges)
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, std::string(k.name) + ": its constant data's range runs past its constlen");
            }
            uint32_t* to = pushed(r);
            for (uint32_t i = 0; i < r.sizeDwords; i++) {
                if (uint64_t(r.startDword + i) * 4 + 4 <= k.constantDataSize) to[i] = k.words[k.constantDataOffset / 4 + r.startDword + i];
            }
            continue;
        }
        uint64_t address = 0, bytes = 0, mapped = 0;
        if (!bound(r.block, &address, &bytes, &mapped)) {
            return false;
        }
        if (r.sizeDwords == 0 || r.sizeDwords % 4 != 0) {
            return refuse(why, std::string(k.name) + ": a constant range of " + n(r.sizeDwords) + " dwords, not a whole number of vec4");
        }
        // The range is ir3's, in whole vec4 and padded: fill_id reads 4 bytes of its constant and the range is 64. The
        // GPU reads the padding too, so the read must stay inside the object's pages, where nothing faults -- not
        // inside the length the program bound. Metal binds 4 bytes by -setBytes:length:atIndex: to such a kernel as
        // a matter of course (the plug-in's test on the phone, 28 October), and a refusal here failed that dispatch.
        if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
            return refuse(why, std::string(k.name) + ": constant buffer " + n(r.block) + "'s range at vec4 " + n(r.offsetVec4) + " runs past its constlen");
        }
        // ... and where it runs off them, this processor loads the range itself: the bound bytes it covers, zeros for the
        // padding (render.cpp: pushedRanges, for the draw iOS 27's window server binds that way)
        if (uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4 > mapped) {
            const Binding& x = buffers[r.block];
            if (x.buffer->contents() == nullptr) {
                return refuse(why, std::string(k.name) + " reads " + n(r.sizeDwords * 4) + " bytes at " + n(r.startDword * 4) + " of constant buffer " + n(r.block) +
                                       "; " + n(bytes) + " are bound and " + n(mapped) + " mapped behind the offset, and nothing maps them here to load from");
            }
            uint32_t* to = pushed(r);
            const uint8_t* at = static_cast<const uint8_t*>(x.buffer->contents()) + x.offset;
            for (uint32_t i = 0; i < r.sizeDwords; i++) {
                const uint64_t byte = uint64_t(r.startDword + i) * 4;
                if (byte + 4 <= bytes) memcpy(&to[i], at + byte, 4);
            }
            continue;
        }
        const uint64_t from = address + 4ull * r.startDword;
        if (from % 16 != 0) {
            const Binding& x = buffers[r.block];
            if (x.buffer->contents() == nullptr) {
                return refuse(why, std::string(k.name) + ": constant buffer " + n(r.block) + " is bound at an address the CP cannot load from (not a multiple of 16) and is mapped nowhere to copy from");
            }
            memcpy(pushed(r), static_cast<const uint8_t*>(x.buffer->contents()) + x.offset + 4ull * r.startDword, 4ull * r.sizeDwords);
            continue;
        }
        ranges.push_back({from, {}, r.offsetVec4, r.sizeDwords / 4});
    }
    if (bindings.threadgroupBasesUbo != 0 && !basesPushed) {
        // read with an ldc instead, it would read the descriptor above, which names nothing: base 0, the first argument's bytes
        return refuse(why, std::string(k.name) + ": ir3 did not push its threadgroup arguments' bases into its constants");
    }

    // --- nothing is refused from here on: the numbers (dispatch_packets.hpp) ---
    // NTEX ir3's num_samp, as Gallium writes it; NSAMP the same while it fits its 5 bits, which is every kernel with
    // 16 textures or fewer. Past them (ir3 counts each image at its Metal index on top of the textures:
    // vfx_hybrid_composite's 20 textures and images at 17 and 18 come to 39) NSAMP counts what it names, the sampler
    // states: the highest the kernel samples with, plus one
    uint32_t nsamp = k.numSamp;
    if (nsamp > 31) {
        nsamp = 1;
        for (uint32_t i = 0; i < 32; i++)
            if (k.samplerMask >> i & 1) nsamp = i + 1;
        nsamp = std::min(nsamp, 31u);
    }
    const uint32_t* direct = words.data();
    for (Range& r : ranges) {
        if (r.words.count != 0) r.words.at = direct, direct += r.words.count;
    }
    d = Dispatch{};
    Shader& s = d.kernel;
    s.code = program;
    if (k.pvtmemSize != 0) s.privateAt = pm.address, s.privatePerFiber = pm.perFiber, s.privatePerSp = pm.perSp, s.privatePerWave = pm.perWave;
    s.immediates = {imm.data(), imm.size()}, s.ranges = {ranges.data(), ranges.size()}, s.ubos = {ubos.data(), ubos.size()};
    s.instructions = k.instrlen, s.constants = k.constlen, s.samplers = k.numSamp, s.buffers = nibo;
    s.full = uint32_t(k.maxReg + 1), s.half = uint32_t(k.maxHalfReg + 1), s.branches = k.branchstackHw;
    s.is = when(k.mergedRegs, Shader::kMerged) | when(k.earlyPreamble, Shader::kEarlyPreamble) | when(k.doubleThreadsize, Shader::kDoubled);
    s.immediatesAt = k.immediatesOffsetVec4;
    if (o.texState) s.textures = numTex, s.textureSamplers = numSampDesc;
    d.table = table, d.indirect = indirect;
    for (int i = 0; i < 3; i++) d.groups[i] = groups[i], d.local[i] = local[i];
    d.shared = shared, d.samplerStates = nsamp;
    d.preload = std::min({k.instrlen, kInstrCacheSize, o.preloadCap != 0 ? o.preloadCap : kInstrCacheSize});
    d.groupId = k.workGroupIdRegid, d.localId = k.localIdRegid;
    d.is = when(o.prelude, Dispatch::kPrelude) | when(o.tpState, Dispatch::kTextureMode) | when(o.invalidateCmd, Dispatch::kDropsLoads) |
           when(o.hlsqCopies, Dispatch::kCopies) | when(o.pvtmemZero, Dispatch::kNoPrivate) | when(o.invalidate, Dispatch::kInvalidates) |
           when(o.marker, Dispatch::kMarker) | when(k.instrlen > d.preload, Dispatch::kLong) | when(o.tail && o.tailRbDone, Dispatch::kDone) |
           when(o.tail && o.tailCacheFlush, Dispatch::kFlushed) | when(o.tailTimestampBit, Dispatch::kTimestamps);
    if (k.numwgConstRegid != kNoConstRegid) d.counts = int32_t(k.numwgConstRegid / 4);
    d.params = k.driverParamsOffsetVec4;
    if (indirect != 0) {
        // the fourth words of the two vec4 the counts are loaded over, as the direct loads had them: the slot's own fourth
        // immediate, and the params' work_dim
        uint32_t* lanes = reinterpret_cast<uint32_t*>(tableCpu + kTableIndirectAt);
        const size_t at = size_t(k.numwgConstRegid - k.immediatesOffsetVec4 * 4) + 3;
        lanes[3] = k.numwgConstRegid != kNoConstRegid && at < imm.size() ? imm[at] : 0;
        lanes[7] = 3;
    }
    return true;
}
}  // namespace

static bool encodeAny(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
                      const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    Scratch scratch;
    if (!prepare(scratch, k, groups, indirect, local, bindings, immediates, program, table, tableCpu, why, o)) return false;
    dispatch_packets::write(stream, scratch.dispatch);
    return true;
}

bool encode(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], const uint32_t local[3], const Bindings& bindings,
            const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    return encodeAny(stream, k, groups, 0, local, bindings, immediates, program, table, tableCpu, why, o);
}

bool encodeIndirect(pm4::Stream& stream, const Kernel& k, uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
                    const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    if (indirect == 0 || indirect % 4 != 0) {
        return refuse(why, "an indirect dispatch's counts at " + n(indirect) + ": a buffer's address, a multiple of 4");
    }
    const uint32_t none[3] = {0, 0, 0};
    return encodeAny(stream, k, none, indirect, local, bindings, immediates, program, table, tableCpu, why, o);
}

}  // namespace compute

bool CommandBuffer::dispatch(const Kernel& k, const uint32_t groups[3], const uint32_t* local, const std::vector<Binding>& buffers,
                             const uint32_t* immediates, const compute::Options& options) {
    Bindings b;
    b.buffers = buffers;
    return dispatch(k, groups, local, b, immediates, options);
}

bool CommandBuffer::dispatch(const Kernel& k, const uint32_t groups[3], const uint32_t* local, const Bindings& bindings,
                             const uint32_t* immediates, const compute::Options& options) {
    return dispatchAny(k, groups, nullptr, 0, local, bindings, immediates, options);
}

bool CommandBuffer::dispatchIndirect(const Kernel& k, const Buffer& args, uint64_t offset, const uint32_t* local, const Bindings& bindings,
                                     const uint32_t* immediates, const compute::Options& options) {
    if (offset % 4 != 0 || offset > args.length() || 12 > args.length() - offset) {
        return fail("an indirect dispatch's counts at " + std::to_string(offset) + " of a " + std::to_string(args.length()) +
                    "-byte buffer: three words inside it, at a multiple of 4");
    }
    return dispatchAny(k, nullptr, &args, offset, local, bindings, immediates, options);
}

bool CommandBuffer::dispatchAny(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t offset, const uint32_t* local,
                                const Bindings& bindings, const uint32_t* immediates, const compute::Options& options) {
    if (status_ > kEnqueued) {
        return fail("dispatch after commit");
    }
    if (!freshen(bindings)) return false;
    std::string why;
    if (recorder_ != nullptr) {
        const uint32_t size[3] = {local != nullptr ? local[0] : k.localSize[0], local != nullptr ? local[1] : k.localSize[1], local != nullptr ? local[2] : k.localSize[2]};
        if (!recorder_->dispatch(k, groups, args, offset, size, bindings, &why)) return refuseWork(why);
        counts_.dispatches++;
        useForDispatch(k, args, bindings);
        return true;
    }
    const uint64_t program = programAddress(k, &why);
    if (program == 0) {
        return fail(std::string("no memory for the program: ") + why);
    }
    Piece table;
    if (!piece(compute::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the descriptors: ") + why);
    }
    uint32_t loc[3] = {k.localSize[0], k.localSize[1], k.localSize[2]};
    if (local != nullptr) {
        for (int i = 0; i < 3; i++) loc[i] = local[i];
    }
    // private memory is the queue's, as for a draw: the kernel spills into it, so the submission names it for writing
    Bindings withScratch;
    const Bindings* b = &bindings;
    std::shared_ptr<Buffer> scratch;
    if (k.pvtmemSize != 0) {
        withScratch = bindings;
        scratch = queue_.privateMemory(k.pvtmemSize, k.pvtmemPerWave, &withScratch.privateMemory, &why);
        if (scratch == nullptr) {
            return fail(std::string("no private memory: ") + why);
        }
        b = &withScratch;
    }
    static thread_local compute::Scratch made;
    const uint32_t none[3] = {0, 0, 0};
    if (!compute::prepare(made, k, args != nullptr ? none : groups, args != nullptr ? args->gpuAddress() + offset : 0, loc, *b, immediates, program,
                          table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.dispatches++;
    hwInited_ = false;
    ccuSysmem_ = false;
    closePass(true);   // a dispatch reads what the draws before it wrote: their pass's tail first
    stampStart(kPassDispatch, groups ? groups[0] : 0, groups ? groups[1] : 0);
    stream_.nop();
    dispatch_packets::write(stream_, made.dispatch);
    stampEnd();
    if (scratch != nullptr) use(*scratch, true);
    useForDispatch(k, args, bindings);
    return true;
}

void CommandBuffer::useForDispatch(const Kernel& k, const Buffer* args, const Bindings& bindings) {
    for (const Binding& bb : bindings.buffers) {
        if (bb.buffer != nullptr) {
            use(*bb.buffer, true);
        }
    }
    if (args != nullptr) use(*args, false);   // the CP reads the counts from it as it runs
    // every texture bound, the kernel's or not (an extra one is harmless to name): its memory is used for the flight and
    // kept alive until completion, written when the kernel stores through it
    for (size_t i = 0; i < bindings.textures.size(); i++) {
        const Texture* t = bindings.textures[i];
        if (t == nullptr) continue;
        bool writes = i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].write;
        // (or a mip level of it the kernel stores into through a level slot)
        for (uint32_t s = 0; s < kMaxTextureSlots && !writes; s++) {
            writes = k.textures[s].kind == kTexImage && k.textures[s].write && k.textures[s].levelOf == i + 1;
        }
        use(*t->buffer(), writes);
        keep(t->buffer());
    }
}

}  // namespace arcturus::engine

#include "core/compute.hpp"

#include <algorithm>
#include <cstring>

#include "adreno/a6xx.hpp"
#include "adreno/dispatch_packets.hpp"
#include "adreno/draw_buffers.hpp"
#include "adreno/stage_state.hpp"
#include "core/command.hpp"
#include "core/dispatch_state.hpp"
#include "core/recorder.hpp"
#include "core/texture.hpp"
#include "core/command_render.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine {

namespace compute {

namespace {

using namespace a6xx;
using dispatch_packets::Dispatch, dispatch_packets::Shader;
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

// A dispatch as numbers and all they name, kept for the thread's next with its memory
struct Scratch {
    std::vector<uint32_t> imm;
    draw_buffers::Constants taken;
    uint32_t words[draw_buffers::kWords];
    Dispatch dispatch;
};

// A dispatch checked and made into numbers, SCRATCH.dispatch: direct (GROUPS) or indirect (the counts at INDIRECT, GROUPS then
// zeros)
bool prepare(Scratch& scratch, const Kernel& k, const uint32_t groups[3], uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
             const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    std::vector<uint32_t>& imm = scratch.imm;
    draw_buffers::Constants& taken = scratch.taken;
    Dispatch& d = scratch.dispatch;
    const std::vector<Binding>& buffers = bindings.buffers;
    const dispatch_state::State state = dispatch_state::stateOf(k, indirect == 0 ? groups : nullptr, local, bindings);
    if (const auto refused = dispatch_state::check(state); refused.what != 0) return refuse(why, dispatch_state::words(refused, k.name));
    const uint32_t shared = state.shared;
    // --- the program, and the queue's private memory for what it spills ---
    for (const auto& refused : {stage_state::check(stage_state::stateOf(k)), stage_state::checkPrivate(stage_state::privateOf(k, bindings.privateMemory))}) {
        if (refused.what != 0) return refuse(why, stage_state::words(refused, k.name));
    }
    const PrivateMemory& pm = bindings.privateMemory;
    // --- its constants: the ranges ir3 pushes, and the descriptors its ldc read through ---
    draw_buffers::Bound given[kMaxVertexBuffers];
    draw_buffers::Stage constants = draw_buffers::constantsOf(k, program, draw_buffers::boundOf(bindings, given));
    constants.bases = {bindings.threadgroupBases.data(), bindings.threadgroupBases.size()}, constants.basesUbo = bindings.threadgroupBasesUbo;
    if (const auto refused = draw_buffers::constants(constants, &taken, scratch.words); refused.what != 0) return refuse(why, draw_buffers::words(refused, k.name, k.constlen));
    // --- the buffers: one descriptor per IBO slot, sized as the kernel declared or as the buffer is ---
    uint32_t nibo = std::max(k.numBufs, k.numIbos);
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
    d = Dispatch{};
    Shader& s = d.kernel;
    s.code = program;
    if (k.pvtmemSize != 0) s.privateAt = pm.address, s.privatePerFiber = pm.perFiber, s.privatePerSp = pm.perSp, s.privatePerWave = pm.perWave;
    s.immediates = {imm.data(), imm.size()}, s.ranges = {taken.ranges, taken.rangeCount}, s.ubos = {taken.ubos, taken.uboWords};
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

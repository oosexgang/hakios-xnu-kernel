// A render pass as a command buffer records it: its draws joined into one, each with only the state that changed since the
// draw before, in tiles or straight to memory; and what closes the pass. render.cpp makes a draw's words, this decides
// which of them the GPU has to read.
//
// SPDX-License-Identifier: MIT
#include "arcturus-engine/render.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/command.hpp"
#include "arcturus-engine/cpu.hpp"
#include "arcturus-engine/texture.hpp"
#include "command_render.hpp"
#include "packets.hpp"
#include "render_shared.hpp"

namespace arcturus::engine {

namespace {
// What of a draw's words is its program, as Gallium's program state object and turnip's PROGRAM_CONFIG and shader draw
// states have it: HLSQ_INVALIDATE_CMD, the stages' SP_xS_CONFIG / HLSQ_xS_CNTL, each stage's CTRL_REG0, INSTRLEN, the
// OBJ_START block and HW_STACK_OFFSET, and the preloads of its code (ST6_SHADER into SB6_VS_SHADER / SB6_FS_SHADER).
// Both witnesses invalidate and preload only when the program changes, and load the constants, textures and samplers of
// every draw without an invalidate; this driver did both for every draw -- in a pass in tiles, in every tile again:
// Maps' 106 draws in 112 tiles preloaded their code some 12 000 times a frame.
bool programRegister(uint32_t reg) {
    using namespace a6xx;
    switch (reg) {
    case REG_A6XX_HLSQ_INVALIDATE_CMD:
    case REG_A6XX_SP_VS_CONFIG: case REG_A6XX_HLSQ_VS_CNTL: case REG_A6XX_SP_HS_CONFIG: case REG_A6XX_HLSQ_HS_CNTL:
    case REG_A6XX_SP_DS_CONFIG: case REG_A6XX_HLSQ_DS_CNTL: case REG_A6XX_SP_GS_CONFIG: case REG_A6XX_HLSQ_GS_CNTL:
    case REG_A6XX_SP_FS_CONFIG: case REG_A6XX_HLSQ_FS_CNTL:
    case REG_A6XX_SP_VS_CTRL_REG0: case REG_A6XX_SP_VS_INSTRLEN: case REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET:
    case REG_A6XX_SP_FS_CTRL_REG0: case REG_A6XX_SP_FS_INSTRLEN: case REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET:
        return true;
    default:
        return (reg >= REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET + 7) ||
               (reg >= REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 7);
    }
}
// ...and a load of a stage's code (W: the packet's first word)
bool programLoad(uint32_t opcode, uint32_t w) {
    using namespace a6xx;
    if (opcode != CP_LOAD_STATE6 && opcode != CP_LOAD_STATE6_GEOM && opcode != CP_LOAD_STATE6_FRAG) return false;
    const uint32_t type = (w & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
    const uint32_t block = (w & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
    return type == ST6_SHADER && (block == SB6_VS_SHADER || block == SB6_FS_SHADER);
}
// the program part of a draw's words, in order (each register write as reg, value; each load as its words)
void programPart(const std::vector<uint32_t>& w, std::vector<uint32_t>* out) {
    out->clear();
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            for (uint32_t k = 0; k < h.count; k++) {
                if (programRegister(h.reg + k)) out->push_back(h.reg + k), out->push_back(w[i + 1 + k]);
            }
        } else if (h.count != 0 && programLoad(h.opcode, w[i + 1])) {
            out->insert(out->end(), w.begin() + ptrdiff_t(i), w.begin() + ptrdiff_t(i + 1 + h.count));
        }
        i += 1 + h.count;
    }
}
}  // namespace

// a pass's words onto the command buffer's stream, packet by packet, behind a NOP that marks where an encoder began
// (for whoever reads the stream back)
void appendStream(pm4::Stream& to, const pm4::Stream& from) {
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            to.registers(h.reg, &w[i + 1], h.count);
        } else {
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
}

// appendStream for the draws of one pass, leaving out every register write that puts the value the register already
// holds from earlier in the pass (REGS, as written so far). A draw re-emits all of its state -- 519 of a lone draw's 588
// words are register writes -- and CoreAnimation's draws in one pass differ in a handful, while the command processor's
// time for a draw (12.4 us measured, probe "pass cost") goes on reading them. Written whatever it holds: a register
// that is a command (HLSQ_INVALIDATE_CMD). Forgotten: everything, at a packet that may change registers behind the
// stream's back -- anything but the waits, loads, draws, events and markers a draw is made of.
bool appendDeduped(pm4::Stream& to, const pm4::Stream& from, CommandBuffer::RegShadow& regs) {
    bool forgot = false;
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    // (the program the draw before had, in this stream: its invalidate and preloads left out -- programPart)
    static thread_local std::vector<uint32_t> program;
    programPart(w, &program);
    const bool sameProgram = !program.empty() && program == regs.program;
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k, value = w[i + 1 + k];
                const bool same = (regs.hold(reg, value) && reg != REG_A6XX_HLSQ_INVALIDATE_CMD) || (sameProgram && reg == REG_A6XX_HLSQ_INVALIDATE_CMD);
                if (!same) {
                    if (runLen == 0) runStart = k;
                    runLen++;
                } else if (runLen != 0) {
                    to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
                    runLen = 0;
                }
            }
            if (runLen != 0) to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_LOAD_STATE6_GEOM:
            case CP_LOAD_STATE6_FRAG: case CP_LOAD_STATE6: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                regs.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here)
                forgot = true;
                break;
            }
            if (!(sameProgram && h.count != 0 && programLoad(h.opcode, w[i + 1]))) to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    if (!forgot) regs.program = program;
    return forgot;
}

// What the draws of tiled passes cost in words, for a diagnostic (arcturus_engine_draw_stats: the plug-in prints them with
// metal_fps=sample): relaxed counters, read and cleared by whoever asks
namespace drawstats {
std::atomic<uint64_t> draws{0}, wordsIn{0}, regPackets{0}, regPacketsKept{0}, regsHeld{0}, hintMisses{0}, groupsSeen{0},
    groupsSameSeg{0}, groupsSameContent{0}, groupsBuilt{0}, wordsToGpu{0}, joined{0}, contentWords{0};
std::atomic<uint64_t> builtBy[8], wordsBy[8], segWordsBy[8];   // (by group: built, their contents' words, the draw's own words in them)
std::atomic<uint64_t> staticOverlap{0};   // (registers a draw's other words wrote that its static group holds: must stay 0)
// (kGmemVerifyStatics: draws whose static group was found by the key, those whose own static words differed from the
// group's, and the first difference since it was last read)
std::atomic<uint64_t> staticChecked{0}, staticMismatch{0};
std::mutex staticMismatchLock;
std::string staticMismatchFirst;
uint32_t changed[0x10000];   // (how often each register's packet was kept: a value it did not hold; races are of no matter here)
uint32_t loads[256];         // (and the loads by opcode, state block and type: CP_LOAD_STATE6's word 0 bits 18-21 and 14-15)
}  // namespace drawstats

namespace {
// The draw-state group of a register a draw writes (CommandBuffer::appendGrouped): the program (programPart: the
// invalidate, the stages' configuration, their code's preloads) first -- set only when the program changes, and then
// the resources' with it --, the rest of the stages' (SP_*, TPL1_*, HLSQ_*, with the constants', textures' and
// samplers' loads), the rasterizer's (GRAS_*), the colour and depth blocks' (RB_*), the varyings' (VPC_*), the
// primitives' and the vertex fetch's (PC_*, VFD_*), the rest. The command processor runs the groups set for a draw in
// the order of their ids. A group is set again only when what it holds changes: most draws of a pass change the
// resources' (their tables) and the vertex fetch's, and little else.
uint32_t drawGroupOf(uint32_t reg, bool oneProgram = false) {
    if (programRegister(reg)) return oneProgram ? 1 : 0;
    if (reg >= 0xa800 && reg < 0xc000) return 1;
    if (reg >= 0x8000 && reg < 0x8800) return 2;
    if (reg >= 0x8800 && reg < 0x9000) return 3;
    if (reg >= 0x9000 && reg < 0x9800) return 4;
    if (reg >= 0x9800 && reg < 0xa800) return 5;
    return 6;
}
}  // namespace

constexpr uint32_t kGroupedFromTiles = 8;   // (CommandBuffer::draw: a pass of fewer tiles keeps its draws' state inline)
constexpr uint32_t kDrawGroupModes = a6xx::CP_SET_DRAW_STATE__0_BINNING | a6xx::CP_SET_DRAW_STATE__0_GMEM | a6xx::CP_SET_DRAW_STATE__0_SYSMEM;

// appendDeduped for a pass in tiles: the draw's registers and loads go into draw-state groups (OpenPass::DrawGroup), and
// what the tiles read for the draw is a CP_SET_DRAW_STATE naming the groups that changed, then the draw. The command
// processor runs a group's words only when a draw it does not skip comes (the firmware skips the draw states of a
// draw it skips: tu_cmd_buffer.cc's note on draws of no instances), so a tile the draw misses (the binning pass's
// visibility, USE_VISIBILITY) costs it some ten words, not the draw's hundred-odd. Read again in every tile, the draws'
// own words were 29% of Maps' 4x pass of 112 tiles: 3.6 ms of 12.5 when they were read twice (mapsab3, 26.11). A group
// holds all of its registers -- those this draw leaves out (a joined draw of the same static state writes fewer) as
// the pass's last values --, since only the last group set before a drawn draw is run. Packets the registers are not
// safe across (anything but a draw's own: waits, events, markers, loads, draws) have every group set again.
bool CommandBuffer::appendGrouped(pm4::Stream& to, const pm4::Stream& from, const StaticUse* su) {
    using namespace a6xx;
    OpenPass& p = *open_;
    const bool oneProgram = (gmemOff_ & kGmemGroupsOneProgram) != 0, allDirty = (gmemOff_ & kGmemGroupsAllDirty) != 0;
    static thread_local pm4::Stream seg[OpenPass::kDrawGroups], content;
    static thread_local std::vector<uint32_t> wrote[OpenPass::kDrawGroups];
    /*
     * A draw's words hold all of its state, and the draw before's mostly the same: CoreAnimation's draws of a pass differ
     * in a vertex buffer's address, a texture, a constant or two. Taking every register of every draw apart into the
     * groups was a fifth of backboardd's processor time while the home screen's pages moved or Control Center opened
     * (27.11, ~20 of the 32 us a draw cost). A register packet whose every value the groups' registers hold already
     * changes nothing: in the contents those registers come among the ones the draw leaves out, with the same values --
     * as a joined draw's registers it does not write do. So such a packet is left out, and a group no other word of the
     * draw touches is not built again. What the groups hold is looked up in a copy indexed by register, the encoding
     * thread's (thread_local; MIRROR.gen marks the entries of a pass: a pass taken up on another thread, or a new one,
     * gets a new mark -- 64 bits, never reused). Never the program's registers: their order is part of the program
     * (HLSQ_INVALIDATE_CMD, written again, is a command).
     */
    static constexpr uint32_t kMirrored = 0x10000;
    // (a register's value and its pass's mark side by side, 8 bytes: one cache line for both where two arrays of 256 and
    // 512 KB took two -- the packet check was a fifth of appendGrouped's time on the phone, smp6. The marks are this
    // thread's own count of passes, 32 bits: at its wrap every entry is cleared, so an old pass's never passes for a new one's)
    struct Slot {
        uint32_t value, gen;
    };
    struct Mirror {
        std::vector<Slot> slot = std::vector<Slot>(kMirrored, Slot{0, 0});
        uint32_t last = 0;
        uint32_t newGen() {
            if (++last == 0) {
                std::fill(slot.begin(), slot.end(), Slot{0, 0});
                last = 1;
            }
            return last;
        }
    };
    static thread_local Mirror mirror;
    if (p.groupMirror != &mirror || p.groupGen == 0) {
        p.groupMirror = &mirror;
        p.groupGen = mirror.newGen();
    }
    const uint32_t gen = uint32_t(p.groupGen);
    bool forgot = false;
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        seg[g].clear();
        wrote[g].clear();
    }
    const bool statsOn = profile_;
    auto hold = [&](uint32_t g, uint32_t reg, uint32_t value) {
        OpenPass::DrawGroup& G = p.groups[g];
        size_t i = G.hint;
        if (__builtin_expect(statsOn, 0)) drawstats::regsHeld.fetch_add(1, std::memory_order_relaxed);
        // (a few places on first: a draw writes its registers in order, but leaves out some the group holds -- 36 of a
        // CoreAnimation draw's 64 missed the place right after the last, and each then searched the whole group)
        size_t near = i;
        while (near < G.regs.size() && near < i + 8 && G.regs[near] < reg) near++;
        if (near < G.regs.size() && G.regs[near] == reg) i = near;
        if (i < G.regs.size() && G.regs[i] == reg) {
            G.values[i] = value;
        } else {
            if (__builtin_expect(statsOn, 0)) drawstats::hintMisses.fetch_add(1, std::memory_order_relaxed);
            auto it = std::lower_bound(G.regs.begin(), G.regs.end(), reg);
            i = size_t(it - G.regs.begin());
            if (it == G.regs.end() || *it != reg) {
                G.regs.insert(it, reg);
                G.values.insert(G.values.begin() + ptrdiff_t(i), value);
            } else {
                G.values[i] = value;
            }
        }
        G.hint = i + 1;
        wrote[g].push_back(reg);
        if (reg < kMirrored && !programRegister(reg)) mirror.slot[reg] = Slot{value, gen};
    };
    /*
     * Where a group's words go: the rest of the group slab, as groupPiece takes it, without a Piece -- its shared_ptr's
     * release, an acquire-release atomic, came right after the copy into write-combined memory and waited for those
     * writes to leave: an eighth of appendGrouped's time on the phone (smp6). A slab of its own when this one is full, or a
     * group too large for one, through groupPiece (command.cpp's kSlabBytes and kPieceAlign: 256 KB and 256 bytes).
     */
    auto groupWords = [&](const std::vector<uint32_t>& c, uint64_t* gpu, uint8_t** cpuOut = nullptr) -> bool {
        constexpr uint64_t kGroupSlabBytes = 256 * 1024, kGroupAlign = 256;
        const uint64_t bytes = (4 * c.size() + kGroupAlign - 1) & ~(kGroupAlign - 1);
        uint8_t* cpu = nullptr;
        if (groupSlab_ != nullptr && bytes <= kGroupSlabBytes / 4 && groupSlabUsed_ <= kGroupSlabBytes && kGroupSlabBytes - groupSlabUsed_ >= bytes &&
            groupSlab_->length() >= kGroupSlabBytes) {
            *gpu = groupSlab_->gpuAddress() + groupSlabUsed_;
            cpu = static_cast<uint8_t*>(groupSlab_->contents()) + groupSlabUsed_;
            groupSlabUsed_ += bytes;
        } else {
            Piece at;
            std::string why;
            if (!groupPiece(4 * c.size(), &at, &why)) {
                fail("no memory for a draw-state group: " + why);
                return false;
            }
            *gpu = at.gpuAddress();
            cpu = at.contents();
        }
        std::memcpy(cpu, c.data(), 4 * c.size());
        if (cpuOut != nullptr) *cpuOut = cpu;
        return true;
    };
    /*
     * The draw's static state (render::encodeInPass's STATICS): group 0 whole, the program's and the pass's alone, made
     * into a group once a pass for each kind of draw and set again by its address whenever a draw of another kind came
     * between -- CoreAnimation's draws take turns among a few programs, and building their program group, and the
     * colour, raster and varying groups their programs changed, for every draw was most of a draw call's time
     * (metal_fps=sample, 28.11: 4.4 groups and 270 words a draw rebuilt for some 64 registers that changed). The
     * other groups never hold a register of it: encodeDraw writes those into STATICS alone.
     */
    uint64_t staticGpu = 0;
    uint8_t* staticCpu = nullptr;
    uint32_t staticCount = 0;
    const std::vector<uint32_t>* staticMark = nullptr;
    if (su != nullptr) {
        if (su->found >= 0 && (gmemOff_ & kGmemStaticsNewCopy) && p.statics[size_t(su->found)].gpu != p.staticSet) {
            // (the bisect's new copy: the found group's words again, at a new address -- once a switch to it)
            OpenPass::StaticGroup& e = p.statics[size_t(su->found)];
            staticCount = e.words;
            if (e.lastCopy != 0 && e.lastCopy == p.staticSet) {
                staticGpu = e.lastCopy;
            } else {
                std::vector<uint32_t> again(e.words);
                std::memcpy(again.data(), reinterpret_cast<const void*>(e.cpu), 4ull * e.words);
                if (!groupWords(again, &staticGpu)) return true;
                e.lastCopy = staticGpu;
            }
        } else if (su->found >= 0) {
            const OpenPass::StaticGroup& e = p.statics[size_t(su->found)];
            staticGpu = e.gpu;
            staticCount = e.words;
        } else if (su->words != nullptr && su->words->size() != 0) {
            // (the registers it holds marked for the pass, this thread's: the other groups must never write one)
            static thread_local std::vector<uint32_t> mark(kMirrored, 0);
            const std::vector<uint32_t>& sw = su->words->words();
            for (size_t i = 0; i < sw.size();) {
                const pm4::Header h = packets::ownHeader(sw[i]);
                if (h.kind == pm4::Header::kRegisters) {
                    for (uint32_t k = 0; k < h.count; k++) {
                        if (h.reg + k < kMirrored) mark[h.reg + k] = gen;
                    }
                }
                i += 1 + h.count;
            }
            staticMark = &mark;
            if (!groupWords(su->words->words(), &staticGpu, &staticCpu)) return true;
            staticCount = uint32_t(su->words->size());
            p.statics.push_back(OpenPass::StaticGroup{su->hash, *su->key, staticGpu, staticCount,
                                                      (gmemOff_ & kGmemVerifyStatics) ? su->words->words() : std::vector<uint32_t>{},
                                                      reinterpret_cast<uintptr_t>(staticCpu)});
            p.lastStaticIdx = int(p.statics.size()) - 1;
            if (__builtin_expect(statsOn, 0)) drawstats::wordsToGpu.fetch_add(staticCount, std::memory_order_relaxed);
        }
    }
    // the groups the draw changes set, before it
    auto setGroups = [&]() -> bool {
        uint32_t entries[3 * OpenPass::kDrawGroups + 3], n = 0;
        if (staticGpu != 0 && (staticGpu != p.staticSet || (gmemOff_ & kGmemStaticsEveryDraw))) {
            // (DIRTY: it loads the program's code and immediates, as the program group's did; the resources' group is set
            // again after it below, as after a program group)
            entries[n++] = setDrawState0(staticCount, kDrawGroupModes | CP_SET_DRAW_STATE__0_DIRTY, 0);
            entries[n++] = uint32_t(staticGpu);
            entries[n++] = uint32_t(staticGpu >> 32);
            p.staticSet = staticGpu;
            /*
             * Group 0 holds the static group now, not the program group the draw before may have set: that one is to be
             * set again before the next draw that has none -- not taken for still there because its words are the same.
             * And the other way round below: a program group set takes group 0 from the static group. Without both, a
             * pass whose draws took turns with and without a static group (RenderBox's large text: its path and
             * accumulator draws) ran draws with another draw's program and state -- the weather widget's temperature and
             * its lines under it not drawn at all in WidgetRenderer (30.11; metal_gmem_off's NoStatics brought them back).
             */
            p.groups[0].last.clear();
            if (gmemOff_ & kGmemStaticsAllAfter) {
                for (uint32_t g = 1; g < OpenPass::kDrawGroups; g++) {
                    p.groups[g].last.clear();
                    p.groups[g].lastSeg.clear();
                }
            }
            drawstats::builtBy[7].fetch_add(1, std::memory_order_relaxed);
        }
        for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
            OpenPass::DrawGroup& G = p.groups[g];
            // (a program set anew invalidates what the stages had loaded: the resources' group set again after it, as
            // turnip's DIRTY shader states are, whatever it holds)
            if (g == 1 && n != 0 && entries[0] >> CP_SET_DRAW_STATE__0_GROUP_ID__SHIFT == 0) G.last.clear();
            /*
             * The same words as the draw before wrote here: then the same registers, so the rest of the group (those it
             * leaves out) are as they were when the group was last built -- only a draw's own words change a group's
             * registers, and the draw before's were these --, and the contents would come out as G.last. Most draws of
             * a pass write all of their state again and change one or two groups of the seven: building and comparing
             * every group for each of them was a fifth of backboardd's time while Control Center opened (27.11).
             */
            const std::vector<uint32_t>& segWords = seg[g].words();
            if (__builtin_expect(statsOn, 0)) drawstats::groupsSeen.fetch_add(1, std::memory_order_relaxed);
            if (!G.last.empty() && segWords == G.lastSeg) {
                if (__builtin_expect(statsOn, 0)) drawstats::groupsSameSeg.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            G.lastSeg = segWords;
            if (seg[g].size() == 0 && (!G.last.empty() || G.regs.empty())) continue;
            // the registers of the group this draw left out, as the pass last had them, then the draw's own words
            std::vector<uint32_t>& W = wrote[g];
            if (!std::is_sorted(W.begin(), W.end())) std::sort(W.begin(), W.end());
            content.clear();
            // (G.regs is sorted too, and asked in order: the place in W only moves on -- a binary search for each of the
            // group's registers was the hottest loop of a draw call, smp2)
            size_t wi = 0;
            auto written = [&](uint32_t r) {
                while (wi < W.size() && W[wi] < r) wi++;
                return wi < W.size() && W[wi] == r;
            };
            for (size_t i = 0; i < G.regs.size();) {
                if (written(G.regs[i])) {
                    i++;
                    continue;
                }
                size_t j = i + 1;
                while (j < G.regs.size() && G.regs[j] == G.regs[j - 1] + 1 && !written(G.regs[j])) j++;
                content.registers(G.regs[i], &G.values[i], uint32_t(j - i));
                i = j;
            }
            content.appendWords(segWords);
            const std::vector<uint32_t>& c = content.words();
            if (__builtin_expect(statsOn, 0)) drawstats::contentWords.fetch_add(c.size(), std::memory_order_relaxed);
            if (c.empty() || c == G.last) {
                if (__builtin_expect(statsOn, 0)) drawstats::groupsSameContent.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (__builtin_expect(statsOn, 0)) {
                drawstats::groupsBuilt.fetch_add(1, std::memory_order_relaxed);
                drawstats::wordsToGpu.fetch_add(c.size(), std::memory_order_relaxed);
                drawstats::builtBy[g].fetch_add(1, std::memory_order_relaxed);
                drawstats::wordsBy[g].fetch_add(c.size(), std::memory_order_relaxed);
                drawstats::segWordsBy[g].fetch_add(G.lastSeg.size(), std::memory_order_relaxed);
            }
            /*
             * Where the group's words go: the rest of the group slab, as groupPiece takes it, without a Piece -- its
             * shared_ptr's release, an acquire-release atomic, came right after the copy into write-combined memory and
             * waited for those writes to leave: an eighth of appendGrouped's time on the phone (smp6). A slab of its own
             * when this one is full, or a group too large for one, through groupPiece (command.cpp's kSlabBytes and
             * kPieceAlign: 256 KB and 256 bytes).
             */
            uint64_t gpu = 0;
            if (!groupWords(c, &gpu)) return false;
            G.last = c;
            if (g == 0) p.staticSet = 0;   // (group 0 is the program group's now: a static group is set again, above)
            // (DIRTY on the programs': it loads state, which runs again however the group was set before -- turnip's)
            entries[n++] = setDrawState0(uint32_t(c.size()), kDrawGroupModes | (g <= 1 || allDirty ? CP_SET_DRAW_STATE__0_DIRTY : 0u), g);
            entries[n++] = uint32_t(gpu);
            entries[n++] = uint32_t(gpu >> 32);
        }
        if (n != 0) to.packet(CP_SET_DRAW_STATE, entries, n);
        for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
            seg[g].clear();
            wrote[g].clear();
        }
        return true;
    };
    const std::vector<uint32_t>& w = from.words();
    if (__builtin_expect(statsOn, 0)) {
        drawstats::draws.fetch_add(1, std::memory_order_relaxed);
        drawstats::wordsIn.fetch_add(w.size(), std::memory_order_relaxed);
    }
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        if (__builtin_expect(statsOn, 0) && h.kind == pm4::Header::kRegisters) drawstats::regPackets.fetch_add(1, std::memory_order_relaxed);
        if (h.kind == pm4::Header::kRegisters && h.count != 0 && h.reg + h.count <= kMirrored) {
            uint32_t k = 0;
            const Slot* m = &mirror.slot[h.reg];
            while (k < h.count && m[k].gen == gen && m[k].value == w[i + 1 + k]) k++;
            if (k == h.count) {
                i += 1 + h.count;
                continue;
            }
            if (__builtin_expect(statsOn, 0)) {
                drawstats::regPacketsKept.fetch_add(1, std::memory_order_relaxed);
                for (uint32_t q = k; q < h.count; q++) {
                    if (!(m[q].gen == gen && m[q].value == w[i + 1 + q])) drawstats::changed[h.reg + q]++;
                }
            }
        }
        if (h.kind == pm4::Header::kRegisters) {
            if (staticMark != nullptr) {
                for (uint32_t k = 0; k < h.count; k++) {
                    if (h.reg + k < kMirrored && (*staticMark)[h.reg + k] == gen) drawstats::staticOverlap.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (uint32_t k = 0; k < h.count;) {
                const uint32_t g = drawGroupOf(h.reg + k, oneProgram);
                uint32_t n = 1;
                while (k + n < h.count && drawGroupOf(h.reg + k + n, oneProgram) == g) n++;
                seg[g].registers(h.reg + k, &w[i + 1 + k], n);
                for (uint32_t j = 0; j < n; j++) hold(g, h.reg + k + j, w[i + 1 + k + j]);
                k += n;
            }
        } else if (h.opcode == CP_LOAD_STATE6 || h.opcode == CP_LOAD_STATE6_GEOM || h.opcode == CP_LOAD_STATE6_FRAG) {
            if (__builtin_expect(statsOn, 0) && h.count != 0) drawstats::loads[((h.opcode & 3) << 6) | (((w[i + 1] >> 18) & 0xf) << 2) | ((w[i + 1] >> 14) & 3)]++;
            seg[h.count != 0 && programLoad(h.opcode, w[i + 1]) && !oneProgram ? 0 : 1].packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        } else if (h.opcode == CP_DRAW_INDX_OFFSET || h.opcode == CP_DRAW_INDIRECT_MULTI) {
            if (!setGroups()) return true;
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                // (what the registers hold is no longer known here: every group set again before the next draw)
                for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) p.groups[g].last.clear();
                p.staticSet = 0;
                forgot = true;
                break;
            }
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    // (state after the last draw: in the groups' registers already, set again before the next draw)
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        if (seg[g].size() != 0) p.groups[g].last.clear();
    }
    return forgot;
}

bool CommandBuffer::draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings,
                         const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("draw after commit");
    }
    // A compressed texture whose rows this processor changed since the GPU last copied them in (Texture::staging): the
    // copy first, by the 2D engine into the UBWC layout, in a pass of its own before this draw's
    if (recorder_ != nullptr) return drawOnProcessor(program, pass, d, vsBindings, fsBindings);
    if (!freshen(vsBindings, options) || !freshen(fsBindings, options)) return false;
    std::string why;
    // the null texture's slot is the front end's, not the application's: the queue's texture goes there, over anything
    // bound at that index (an application cannot know the index, so whatever it bound there was not meant for it)
    static thread_local Bindings vsWithNull, fsWithNull;
    const Bindings* vsb = &vsBindings;
    const Bindings* fsb = &fsBindings;
    auto assignBindings = [](Bindings* dst, const Bindings& src) {
        dst->buffers.assign(src.buffers.begin(), src.buffers.end());
        dst->textures.assign(src.textures.begin(), src.textures.end());
        dst->samplers.assign(src.samplers.begin(), src.samplers.end());
        dst->privateMemory = src.privateMemory;
        dst->nullMask = src.nullMask;
    };
    for (const auto& [k, given, with, at] : {std::tuple<const Kernel*, const Bindings*, Bindings*, const Bindings**>{&program.vs.k, &vsBindings, &vsWithNull, &vsb},
                                             {&program.fs.k, &fsBindings, &fsWithNull, &fsb}}) {
        for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < k->numTextureSlots; i++) {
            const KernelTexture& kt = k->textures[i];
            if (kt.kind != kTexSampled || kt.fbTarget != 0) continue;
            const bool unbound = i >= given->textures.size() || given->textures[i] == nullptr;
            const bool measured = nullFsTextures_ && k == &program.fs.k;   // (setNullFsTextures: what a draw costs without its reads)
            if (!kt.isNull && !unbound && !measured) continue;
            if (nullTex_ == nullptr && (nullTex_ = queue_.nullTexture(&why)) == nullptr) {
                return fail(std::string("no null texture: ") + why);
            }
            if (*at != with) {
                assignBindings(with, *given);
                *at = with;
            }
            if (with->textures.size() <= i) with->textures.resize(i + 1, nullptr);
            with->textures[i] = nullTex_.get();
            if (!kt.isNull) with->nullMask |= 1u << i;
        }
    }
    for (const auto& [k, from, to] : {std::tuple<const Kernel*, const Bindings**, Bindings*>{&program.vs.k, &vsb, &vsWithNull}, {&program.fs.k, &fsb, &fsWithNull}}) {
        if (k->pvtmemSize == 0) continue;
        PrivateMemory pm;
        std::shared_ptr<Buffer> scratch = queue_.privateMemory(k->pvtmemSize, k->pvtmemPerWave, &pm, &why);
        if (scratch == nullptr) {
            return fail(std::string("no private memory: ") + why);
        }
        if (*from != to) {
            assignBindings(to, **from);
            *from = to;
        }
        to->privateMemory = pm;
        use(*scratch, true);
    }
    // the two programs' words, once per command buffer, and the draw's table, in pieces (command.hpp: Piece): a piece is
    // 256-byte aligned, so SP_xS_OBJ_START is 128-byte aligned as the ST6_SHADER preload wants it (tu_shader.cc:1313-1316)
    const uint64_t vsProgram = programAddress(program.vs.k, &why);
    if (vsProgram == 0) {
        return fail(std::string("no memory for the vertex program: ") + why);
    }
    const uint64_t fsProgram = programAddress(program.fs.k, &why);
    if (fsProgram == 0) {
        return fail(std::string("no memory for the fragment program: ") + why);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why, false)) {
        return fail(std::string("no memory for the draw's table: ") + why);
    }
    // A draw into the open pass's attachments joins it: no batch start, no pass begin and no tail of its own, which a
    // pass per draw spent on every draw (the CCU flush and the cache flush waited for, each time). It joins when the
    // attachments are the same textures, it asks for no Clear (a Clear begins a pass), and the options are the same.
    // (the same level and slice of each: a draw into another face of the cube, or another layer of the depth array, is
    // another pass, whose attachments are other memory)
    bool joins = open_ != nullptr && open_->pass.color0 == pass.color0 && open_->pass.level == pass.level && open_->pass.slice == pass.slice &&
                 open_->pass.depth == pass.depth && open_->pass.depthLevel == pass.depthLevel && open_->pass.depthSlice == pass.depthSlice &&
                 open_->pass.stencil == pass.stencil && !(pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) &&
                 pass.load != LoadAction::kClear &&
                 !(pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) && pass.store == open_->pass.store &&
                 pass.depthStore == open_->pass.depthStore && pass.resolve == open_->pass.resolve && pass.resolveLevel == open_->pass.resolveLevel &&
                 std::memcmp(&open_->options, &options, sizeof options) == 0;
    for (uint32_t i = 0; joins && i < kMaxColorOutputs - 1; i++) {
        // (the attachments past 0 the same textures and stores, none asking for a Clear: the same pass)
        const ColorAttachment &a = pass.more[i], &b = open_->pass.more[i];
        joins = a.texture == b.texture && a.level == b.level && a.slice == b.slice && a.store == b.store && a.resolve == b.resolve &&
                a.resolveLevel == b.resolveLevel && (a.texture == nullptr || a.load != LoadAction::kClear);
    }
    // GMEM is decided as a pass opens, before its first draw is encoded (a draw in a tile is encoded for the tile:
    // encodeInPass). A draw a tile cannot replay ends a GMEM pass and opens a sysmem one of its own.
    std::string gmemWhy;
    const bool tileable = options.gmem && gmem_ && render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
    // (a draw into an attachment the pass's like did not touch, which has no bin: the tiles end before it, as before a
    // draw they cannot replay, and the pass goes on in a pass of its own planned anew; its like's next time has a bin
    // for it -- closePass notes it as touched)
    const uint32_t needs = render::gmemNeeds(program, pass);
    // (a dead attachment's writes are dropped, not missed; a read of one is: GmemPlan::dead)
    const uint32_t fetched = needs & ~render::drawnAttachments(program, pass);
    const uint32_t deadNow = joins && open_->gmem ? open_->plan.dead : 0u;
    const uint32_t wanted = (needs & ~deadNow) | fetched;
    const bool missed = tileable && joins && open_->gmem && (wanted & open_->plan.unplanned) != 0;
    if (missed) {
        open_->missed |= wanted & open_->plan.unplanned;
        if ((fetched & deadNow) != 0) queue_.noteRead(open_->kind, open_->ordinal, fetched & deadNow);
        gmemWhy = "a draw into attachments " + std::to_string(wanted & open_->plan.unplanned) + ", which the pass's like had not touched: no bin";
    }
    if (joins && open_->dual && !tileable) {
        // (recorded both ways: the pass goes on in sysmem, what it has so far onto the stream)
        gmemWhy_ = gmemWhy;
        appendStream(stream_, open_->sysStream);
        open_->sysStream.clear();
        open_->bodies.clear();
        open_->dual = open_->gmem = false;
    }
    if (joins && open_->gmem && (!tileable || missed)) {
        gmemWhy_ = gmemWhy;
        joins = false;
        open_->goesOn = true;
    }
    auto isDirtyCcu = [&](const Buffer* buf) -> bool {
        if (buf == nullptr) return false;
        for (const Buffer* b : dirtyCcu_) {
            if (b == buf) return true;
        }
        return false;
    };
    bool dirtyHit = !dirtyCcu_.empty() && (dirtyCcu_.size() >= 16 || pass.depth != nullptr || pass.stencil != nullptr);
    if (!dirtyHit && !dirtyCcu_.empty()) {
        for (const Bindings* b : {vsb, fsb}) {
            for (const Texture* t : b->textures) {
                if (t != nullptr && isDirtyCcu(t->buffer().get())) {
                    dirtyHit = true;
                    break;
                }
            }
            if (dirtyHit) break;
        }
        if (!dirtyHit) {
            if (pass.color0 != nullptr && isDirtyCcu(pass.color0->buffer().get())) dirtyHit = true;
            for (uint32_t i = 0; !dirtyHit && i < kMaxColorOutputs - 1; i++) {
                const ColorAttachment& a = pass.more[i];
                if (a.texture != nullptr && isDirtyCcu(a.texture->buffer().get())) dirtyHit = true;
            }
        }
    }
    if (joins && dirtyHit) {
        gmemWhy_ = "flushing deferred CCU writes for sampled or loaded target";
        closePass(true);
        joins = false;
    } else if (!joins) {
        closePass();
    }
    render::GmemPlan plan;
    bool gmem = false, dual = false, promoted = false, tunedChoice = false;
    uint64_t tuneKey = 0, kind = 0;
    uint32_t ordinal = 0;
    if (joins) {
        gmem = open_->gmem;
        dual = open_->dual;
        plan = open_->plan;
    } else if (options.gmem && gmem_) {
        gmem = render::gmemPlan(pass, &plan, &gmemWhy_, ~0u, (gmemOff_ & kGmemSquareBins) != 0) && tileable;
        if (!tileable) gmemWhy_ = gmemWhy;
        if (gmem && gmemMaxTiles_ != 0 && plan.samples <= 1 && plan.tiles() > gmemMaxTiles_) {
            gmem = false;
            gmemWhy_ = "more tiles than gmemMaxTiles";
        }
        if (gmem && plan.samples > 1) {
            // A multisample pass in tiles whatever its draws (turnip's fallback_use_bypass: never sysmem with MSAA): in
            // sysmem every sample goes through memory -- Maps' 4x pass, its screen's colour, depth and stencil, 34 ms a
            // frame, a full-screen draw 1 to 7 ms -- where in the bins they never leave the chip and the store writes
            // the resolved pixels alone
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
        } else if (gmem && gmemMinDraws_ != 0) {
            // Both ways, unless this pass's like has had few draws for a while: then it is sysmem and recorded only so
            // (a light pass is most of CoreAnimation's, and recording each of its draws twice was 7.5 us a draw on the
            // phone). By the peak of its recent times, not the last: an animation's heavy passes come between light
            // ones of the same place, and judged by the last time, passes of 80 to 92 draws went to sysmem (the tour's
            // GPU time 2.98 s to 4.42). One that grows past the bar after all stays in sysmem this once.
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            const bool largeTarget = pass.color0 != nullptr && pass.color0->width() >= 512 && pass.color0->height() >= 512 &&
                                     !(gmemOff_ & kGmemAlwaysDual);
            const uint32_t effMin = largeTarget
                                        ? (plan.tiles() <= 16 ? std::min(gmemMinDraws_, 10u)
                                                              : plan.tiles() <= 38 ? std::min(gmemMinDraws_, 12u) : gmemMinDraws_)
                                        : gmemMinDraws_;
            const uint32_t peak = queue_.peakDraws(kind, ordinal), last = queue_.lastDraws(kind, ordinal);
            // (and by what the GPU took for its like, either way: CommandQueue::likeVerdict; keyed by draw-count tier
            // as well as ordinal so heavy multi-draw passes don't trap 1-5 draw passes in 38 GMEM tiles)
            const uint32_t tier = last <= 2 ? 0 : last < 12 ? 1 : last < 36 ? 2 : 3;
            const uint64_t like = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 10 | uint64_t(tier) << 8 | 0xa5)) | 1;
            if (tuning_ && !(gmemOff_ & kGmemByDrawsAlone)) tuneKey = like;
            promoted = tuneKey != 0 && plan.samples <= 1 && last >= std::min(gmemMinDraws_, 4u) &&
                       (peak == 0 || peak >= std::min(gmemMinDraws_, 4u)) && queue_.likeVerdict(like) > 0;
            if (promoted) {
                // tiles alone: its like's times say so whatever its draws (the bar's other side, as below)
            } else if (peak != 0 && (largeTarget ? peak <= 1 : peak < effMin / 2)) {
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(peak) + " at most lately (draws, fetching ones weighted)";
            } else if (last >= effMin && !(gmemOff_ & kGmemAlwaysDual)) {
                // ...and tiles alone for one whose like cleared the bar last time (and so at its peak): the home screen's
                // main pass, some 100 draws every frame, was recorded twice for the one recording closePass then took --
                // the second the window server's processor time in the frame's chain, which waits for the GPU and then
                // encodes. One that comes out light after all is drawn in tiles this once, as the bar's other side of
                // the same guess.
            } else if (peak != 0 && peak < effMin && !(gmemOff_ & kGmemAlwaysDual)) {
                // Passes whose peak never cleared effMin should encode once in sysmem rather than paying 2x CPU
                // double-encoding on every frame; likeVerdict will promote them if sysmem turns out slow.
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(last) + " lately (draws, fetching ones weighted)";
            } else {
                dual = true;
            }
        } else if (gmem && tuning_) {
            // (by what the pass draws into, not where: the plug-in draws into a fresh copy of a surface each frame; and by
            // its place in the buffer and how many draws it had last time, as a class of 1, 2-15, 16-63, 64-127, more:
            // SpringBoard's passes of 80 draws took 13.8 to 16 ms in GMEM against 18.6 to 30.7 in sysmem, its passes of
            // 46 draws 8 to 10 against 7.7 to 8, its light passes 5 against 0.13)
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            const uint32_t last = queue_.lastDraws(kind, ordinal);
            const uint32_t cls = last <= 1 ? 0 : last < 16 ? 1 : last < 64 ? 2 : last < 128 ? 3 : 4;
            tuneKey = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 8 | cls)) | 1;
            gmem = queue_.preferGmem(tuneKey);
            tunedChoice = true;
        }
        // GMEM shared among the attachments the pass's like has touched lately, and those this draw needs and the pass
        // clears, rather than among all it has (gmemPlan's LIKELY): CoreAnimation's main pass in 38 bins, not 56.
        // Not a pass with a depth or stencil: those live in the bins alone (gmemPlan), and a draw into an attachment its
        // like did not touch ends the tiles there -- what they held of the depth is gone, the pass going on loads the
        // depth from memory that never had it, and its draws fail the depth test: RenderBox's icon passes in
        // iconservicesagent (a cleared depth, the coverage attachments touched now and then), Settings' icon drawn
        // without its background (28.11; with metal_gmem_off=65536 whole, and with this: whole, CoreAnimation's own
        // passes, which have no depth, still narrowed)
        if (gmem && kind != 0 && pass.depth == nullptr && pass.stencil == nullptr && !(gmemOff_ & (kGmemEveryAttachment | kGmemNoLikely))) {
            uint32_t likely = queue_.likelyTouched(kind, ordinal), attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t == nullptr) continue;
                attached |= 1u << i;
                if ((i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) likely |= 1u << i;
            }
            // (an attachment past 0 stored by nothing and never read by its like: GmemPlan::dead -- not on a first sight,
            // everRead ~0u, nor where a store, a resolve or this draw's fetch wants it)
            uint32_t dead = 0;
            const uint32_t read = queue_.everRead(kind, ordinal);
            for (uint32_t i = 1; i < kMaxColorOutputs && !(gmemOff_ & kGmemKeepDead) && read != ~0u; i++) {
                const ColorAttachment& a = pass.more[i - 1];
                if (a.texture != nullptr && a.store == StoreAction::kDontCare && a.resolve == nullptr && ((read >> i) & 1) == 0 &&
                    ((fetched >> i) & 1) == 0) {
                    dead |= 1u << i;
                }
            }
            likely = (likely | needs) & ~dead;
            render::GmemPlan narrow;
            if ((attached & ~likely) != 0 && render::gmemPlan(pass, &narrow, nullptr, likely, (gmemOff_ & kGmemSquareBins) != 0)) {
                narrow.dead = dead & narrow.unplanned;
                plan = narrow;
            }
        }
    }
    Piece passTable;
    pm4::Stream head, headSys;
    bool seedQuick = false;
    bool seedNoCcu = false;
    pm4::Stream& body = drawBody_;
    pm4::Stream& bodySys = drawBodySys_;
    body.clear();
    bodySys.clear();
    if (!joins) {
        if (!piece(render::kTableBytes, &passTable, &why, false)) {
            return fail(std::string("no memory for the pass's table: ") + why);
        }
        if (!dirtyCcu_.empty() && (dirtyHit || gmem)) {
            render::flushCcu(stream_, passTable.gpuAddress(), false);
            dirtyCcu_.clear();
            needEndCcuFlush_ = false;
        }
        if (gmem) {
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                const double* cc = i == 0 ? pass.clearColor : pass.more[i - 1].clearColor;
                if (t != nullptr && la == LoadAction::kClear && render::gmemClearWords(t->info(), cc, gmemClearWords_[i])) gmemClears_ |= 1u << i;
            }
            // (a GMEM plan has the depth and stencil only in their bins: their Clear is there too)
            if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) gmemClears_ |= 1u << render::kGmemClearDepthBit;
            if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) gmemClears_ |= 1u << render::kGmemClearStencilBit;
        }
        render::Options passOpts = options;
        if (hwInited_ && options.gmem) passOpts.batchQuick = true;
        if (ccuSysmem_ && options.gmem) passOpts.ccuCntl = false;
        seedQuick = passOpts.batchQuick;
        seedNoCcu = !passOpts.ccuCntl;
        if (!render::encodeBegin(head, pass, passTable.gpuAddress(), passTable.contents(), &why, passOpts, gmemClears_) ||
            (dual && !render::encodeBegin(headSys, pass, passTable.gpuAddress(), passTable.contents(), &why, passOpts))) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
        hwInited_ = true;
        ccuSysmem_ = true;
    }
    render::Options encodeOptions = options;
    encodeOptions.deadMrt = gmem ? uint8_t(plan.dead) : uint8_t(0);
    encodeOptions.staticsExcludeLo = uint8_t(staticsExclude_);
    encodeOptions.staticsExcludeHi = uint8_t(staticsExclude_ >> 8);
    // The state a draw's program and pass alone decide (render::Options' zsNone, mrt, msaaOff, renderCntl, lrzOff, vpc,
    // fsInputs, fsOutputs: register writes and nothing else) is not encoded again for a draw whose program, blending,
    // sample count and options are the last draw's in this pass: deduplication dropped every word of it anyway, and
    // making the words was most of a draw's encoding (some 190 of its 350). Not after a packet that made the
    // deduplication forget what the registers hold (staticKey emptied then).
    // (its bytes in the vector the pass's previous key had: a new one was an allocation every draw)
    static thread_local std::vector<uint8_t> keySpare;
    std::vector<uint8_t> staticKey = std::move(keySpare);
    staticKey.clear();
    if (options.dedupRegs) {
        const size_t baseLen = 2 * sizeof(void*) + 3 * sizeof(uint32_t) + sizeof program.blend + sizeof program.moreBlend + sizeof encodeOptions;
        staticKey.resize(baseLen);
        const void* ptrs[2] = {program.vs.k.words, program.fs.k.words};
        const uint32_t sizes[3] = {program.vs.k.numWords, program.fs.k.numWords, program.samples};
        uint8_t* dst = staticKey.data();
        std::memcpy(dst, ptrs, sizeof ptrs); dst += sizeof ptrs;
        std::memcpy(dst, sizes, sizeof sizes); dst += sizeof sizes;
        std::memcpy(dst, &program.blend, sizeof program.blend); dst += sizeof program.blend;
        std::memcpy(dst, program.moreBlend, sizeof program.moreBlend); dst += sizeof program.moreBlend;
        std::memcpy(dst, &encodeOptions, sizeof encodeOptions);
    }
    /*
     * In a pass whose draws' state goes into draw-state groups, that state as a group of its own (appendGrouped's statics):
     * found by the key among the pass's, it is not encoded at all; else encoded apart, all of it, to be made one. Not for
     * a stage with private memory or device buffers (their state is in the draw's own table), a pass recorded both ways
     * (its sysmem words are the same draw's), or the groups' bisect switches.
     */
    const bool groupedNow = joins ? (open_->gmem && open_->grouped)
                                  : (gmem && plan.tiles() >= kGroupedFromTiles && plan.samples <= 1 && !(gmemOff_ & kGmemInlineState) && options.dedupRegs);
    // (for every draw of such a pass or none: one whose static state went into the groups by register would leave its
    // values there, set again over the static group's by the next draw that rebuilt those groups -- on the phone the GPU
    // hung, 28.11, st1. A stage's private memory is in its static state: its place and layout in the key.)
    /*
     * ... and "for every draw or none" holds by the pass, not by the draw: a draw that cannot have one (a stage's device
     * buffers, an empty key) puts its static state into the groups by register, and a static group after it is then
     * overwritten by those registers as the groups are set again (each tile's start runs them after group 0) -- RenderBox
     * takes turns between such draws and others in one pass, and the weather widget's temperature and lines under it were
     * never drawn in WidgetRenderer (30.11; NoStatics brought them back). So once a draw of the pass went in by register,
     * the rest of the pass does too.
     */
    const bool staticsOk = groupedNow && !dual && !staticKey.empty() && !(joins && open_->nonStatic) &&
                           !(gmemOff_ & (kGmemGroupsOneProgram | kGmemGroupsAllDirty | kGmemNoStatics));
    if (staticsOk) {
        for (const auto& [stage, b] : {std::pair<const Stage*, const Bindings*>{&program.vs, vsb}, {&program.fs, fsb}}) {
            if (stage->k.pvtmemSize == 0) continue;
            const PrivateMemory& pm = b->privateMemory;
            const uint64_t words[3] = {pm.address, uint64_t(pm.perFiber) << 32 | pm.perSp, pm.perWave ? 1u : 0u};
            staticKey.insert(staticKey.end(), reinterpret_cast<const uint8_t*>(words), reinterpret_cast<const uint8_t*>(words) + sizeof words);
        }
    }
    int staticFound = -1;
    uint64_t staticHash = 0;
    static thread_local pm4::Stream staticWords;
    staticWords.clear();
    if (staticsOk) {
        const size_t keyBytes = staticKey.size();
        const uint8_t* keyData = staticKey.data();
        staticHash = 0xcbf29ce484222325ull;
        size_t off = 0;
        for (; off + 8 <= keyBytes; off += 8) {
            uint64_t w;
            std::memcpy(&w, keyData + off, 8);
            staticHash = (staticHash ^ w) * 0x100000001b3ull;
        }
        for (; off < keyBytes; off++) staticHash = (staticHash ^ keyData[off]) * 0x100000001b3ull;
        if (joins) {
            auto match = [&](size_t idx) {
                const OpenPass::StaticGroup& e = open_->statics[idx];
                return e.hash == staticHash && e.key.size() == keyBytes && std::memcmp(e.key.data(), keyData, keyBytes) == 0;
            };
            if (open_->lastStaticIdx >= 0 && size_t(open_->lastStaticIdx) < open_->statics.size() && match(size_t(open_->lastStaticIdx))) {
                staticFound = open_->lastStaticIdx;
            } else {
                for (size_t k = 0; k < open_->statics.size(); k++) {
                    if (match(k)) {
                        staticFound = int(k);
                        open_->lastStaticIdx = staticFound;
                        break;
                    }
                }
            }
        }
        if (staticFound >= 0) drawstats::joined.fetch_add(1, std::memory_order_relaxed);
    } else if (options.dedupRegs && joins && !open_->staticKey.empty() && open_->staticKey == staticKey) {
        drawstats::joined.fetch_add(1, std::memory_order_relaxed);
        encodeOptions.zsNone = encodeOptions.mrt = encodeOptions.msaaOff = encodeOptions.renderCntl = encodeOptions.lrzOff = false;
        encodeOptions.vpc = encodeOptions.fsInputs = encodeOptions.fsOutputs = false;
    }
    if (gmemOff_ & kGmemFetchBarrier) encodeOptions.fbReadOrdered = false;
    if (gmemOff_ & kGmemSysmemUnordered) encodeOptions.fbReadOrderedSysmem = false;
    if (gmem && (gmemOff_ & (kGmemFetchNoBarrier | kGmemOrderAll))) encodeOptions.fbReadBarrier = false;
    if (gmem && (gmemOff_ & kGmemOrderAll)) encodeOptions.fbReadOrderAll = true;
    if (gmem && (gmemOff_ & kGmemHeavyBarrier)) encodeOptions.fbReadBarrierLight = false;
    const bool afterFetch = joins && open_->lastFetched;
    // (a binned pass's draws are skipped by the tiles they miss: USE_VISIBILITY, which an override of 1 ignores)
    if (gmem && (options.gmemBinning || gmemBinning_) && queue_.binningOk() && options.gmemBinningStage < 3) encodeOptions.visCullUse = true;
    if (staticFound >= 0 && (gmemOff_ & kGmemVerifyStatics) && !open_->statics[size_t(staticFound)].copy.empty()) {
        // the static words this draw would have made, against the group found by its key (the table is written again
        // by the draw's own encoding below, with the same words)
        static thread_local pm4::Stream vBody, vStatic;
        vBody.clear();
        vStatic.clear();
        std::string vWhy;
        drawstats::staticChecked.fetch_add(1, std::memory_order_relaxed);
        const std::vector<uint32_t>& was = open_->statics[size_t(staticFound)].copy;
        if (render::encodeInPass(vBody, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, table.gpuAddress(), table.contents(), &vWhy, encodeOptions,
                                 gmem ? &plan : nullptr, afterFetch, &vStatic, false) &&
            vStatic.words() != was) {
            drawstats::staticMismatch.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> l(drawstats::staticMismatchLock);
            if (drawstats::staticMismatchFirst.empty()) {
                const std::vector<uint32_t>& now = vStatic.words();
                size_t at = 0;
                while (at < now.size() && at < was.size() && now[at] == was[at]) at++;
                // (the register or packet the first different word belongs to, in the group's words)
                uint32_t reg = 0, opcode = 0;
                bool isReg = false;
                for (size_t i = 0; i < was.size();) {
                    const pm4::Header h = packets::ownHeader(was[i]);
                    if (at >= i && at <= i + h.count) {
                        isReg = h.kind == pm4::Header::kRegisters;
                        reg = isReg ? h.reg + uint32_t(at - i) - (at > i ? 1 : 0) : 0;
                        opcode = isReg ? 0 : h.opcode;
                        break;
                    }
                    i += 1 + h.count;
                }
                char b[512];
                snprintf(b, sizeof b,
                         "words %zu now %zu, first difference at %zu (%s 0x%x): 0x%08x then, 0x%08x now; vs %p/%u fs %p/%u, programs 0x%llx 0x%llx, "
                         "%zu static groups in the pass",
                         was.size(), now.size(), at, isReg ? "register" : "packet", isReg ? reg : opcode, at < was.size() ? was[at] : 0u,
                         at < now.size() ? now[at] : 0u, static_cast<const void*>(program.vs.k.words), program.vs.k.numWords,
                         static_cast<const void*>(program.fs.k.words), program.fs.k.numWords, (unsigned long long)vsProgram,
                         (unsigned long long)fsProgram, open_->statics.size());
                drawstats::staticMismatchFirst = b;
            }
        }
    }
    if (!render::encodeInPass(body, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, table.gpuAddress(), table.contents(), &why, encodeOptions,
                              gmem ? &plan : nullptr, afterFetch, staticsOk && staticFound < 0 ? &staticWords : nullptr, staticFound >= 0)) {
        gmemClears_ = 0;
        return refuseWork(why);
    }
    if (dual) {
        // the same draw for sysmem: its table the same words but for a fetch's descriptor, which reads memory there
        Piece sysTable = table;
        if (program.fs.fbRead && !piece(render::kTableBytes, &sysTable, &why, false)) {
            gmemClears_ = 0;
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        render::Options sysOptions = encodeOptions;
        sysOptions.visCullUse = options.visCullUse;
        sysOptions.fbReadBarrier = options.fbReadBarrier;
        sysOptions.fbReadOrderAll = false;
        sysOptions.fbReadBarrierLight = options.fbReadBarrierLight;
        if (!render::encodeInPass(bodySys, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, sysTable.gpuAddress(), sysTable.contents(), &why,
                                  sysOptions, nullptr, joins && open_->lastFetched)) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    if (!joins) {
        size_t tuneIdx = ~size_t(0);
        {
            const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
            const size_t stamped = profiled_.size();
            stampStart(kPassDraw, first ? first->width() : 0, first ? first->height() : 0);
            if (profiled_.size() > stamped) {
                tuneIdx = profiled_.size() - 1;
                profiled_[tuneIdx].tuneKey = tuneKey;
                // (why not GMEM, pass by pass: the last reason alone named whichever pass came last, and the heavy
                // full-screen pass of SpringBoard's "home" stayed in sysmem without its reason ever being seen)
                if (!gmem) {
                    profiled_.back().sysmemWhy = !(options.gmem && gmem_) ? std::string("GMEM off (metal_gmem=1 turns it on)")
                                                 : tunedChoice            ? std::string("the queue measured such passes cheaper in sysmem")
                                                 : gmemWhy_.empty()       ? std::string("not said")
                                                                          : gmemWhy_;
                }
            }
        }
        open_ = takePass();
        open_->pass = pass;
        open_->options = options;
        open_->table = passTable.gpuAddress();
        // (what was undefined as the pass opened, before its own writes make it defined: a Load of it loads nothing)
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
            if (t != nullptr && t->buffer()->discarded() && !(gmemOff_ & kGmemLoadUndefined)) open_->undefined |= 1u << i;
        }
        if ((dual || options.dedupRegs) && (seedQuick || seedNoCcu)) {
            render::Options seedOpts = options;
            seedOpts.batchQuick = seedQuick;
            seedOpts.ccuCntl = !seedNoCcu;
            render::seedBatchStaticRegs(open_->regs, seedOpts);
        }
        if (dual) {
            appendDeduped(open_->sysStream, headSys, open_->regs);
            open_->headGmem = std::move(head);
        } else if (options.dedupRegs) {
            appendDeduped(stream_, head, open_->regs);
        } else {
            appendStream(stream_, head);
        }
        open_->dual = dual;
        open_->gmem = gmem;
        open_->plan = plan;
        open_->clears = gmemClears_;
        memcpy(open_->clearWords, gmemClearWords_, sizeof open_->clearWords);
        gmemClears_ = 0;
        open_->kind = kind;
        open_->ordinal = ordinal;
        open_->tuneIdx = tuneIdx;
        open_->promoted = promoted;
        // (draw-state groups for a pass of several tiles: a tile or two reads every draw anyway, and the groups cost the
        // processor here what the deduplication does. Not a multisample one: Maps' 4x pass draws layers that reach
        // nearly every tile, so few draws are skipped, and a drawn draw's whole groups cost the tiles more than the
        // inline words' differences -- 11.90 ms a frame with groups against 11.51 inline, where the window server's
        // passes took 8.87 against 10.07 (mapsab5, metal_gmem_cycle, 26.11))
        open_->grouped = gmem && plan.tiles() >= kGroupedFromTiles && plan.samples <= 1 && !(gmemOff_ & kGmemInlineState) && options.dedupRegs;
        useAttachments(pass);
        counts_.passes++;
    }
    if (open_->gmem) {
        uint32_t a[4];
        if (render::drawArea(pass, d, a)) {
            open_->area[0] = std::min(open_->area[0], a[0]);
            open_->area[1] = std::min(open_->area[1], a[1]);
            open_->area[2] = std::max(open_->area[2], a[2]);
            open_->area[3] = std::max(open_->area[3], a[3]);
        }
        open_->written |= render::drawnAttachments(program, pass) & ~open_->plan.dead;   // (a dead one's writes dropped)
        for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < program.fs.k.numTextureSlots; i++) {
            if (program.fs.k.textures[i].fbTarget != 0) open_->read |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
        }
    }
    // (a barrier as render::encodeInPass puts it: in tiles before the first fetch of a run of them, in sysmem before each)
    open_->barriers += program.fs.fbRead != 0 && (!open_->gmem || !afterFetch) ? 1 : 0;
    open_->lastFetched = program.fs.fbRead != 0;
    open_->wroteSsbo = open_->wroteSsbo || program.vs.k.numSsbos != 0 || program.fs.k.numSsbos != 0;
    open_->fetches += program.fs.fbRead != 0 ? 1 : 0;
    open_->draws++;
    pm4::Stream& into = open_->gmem ? open_->bodies : stream_;
    // (each draw listed; a draw of a sysmem pass timed as well, one in tiles not: its tiles' draws interleave)
    const bool listed = profileDraws_ && drawsProfiled_.size() < kMaxProfiledDraws;
    const bool timed = listed && !open_->gmem;
    if (listed) {
        DrawTime dt{program.name != nullptr ? program.name : "?", 0};
        dt.name += " fs:" + std::to_string(program.fs.k.numWords) + "w v:" + std::to_string(d.vertexCount) + (program.blend.enabled ? " blend" : "");   // (which variant: one function's pipelines differ by their constants)
        // (and what its fragment stage samples: a draw's cost is mostly its texture reads, which the name does not tell)
        for (size_t i = 0; i < fsBindings.textures.size(); i++) {
            const Texture* t = fsBindings.textures[i];
            if (t == nullptr || ((fsBindings.nullMask >> i) & 1)) continue;
            dt.name += " " + std::to_string(i) + ":" + std::to_string(t->width()) + "x" + std::to_string(t->height()) + "/" + t->info().name +
                       (t->levels() > 1 ? "/" + std::to_string(t->levels()) + "levels" : std::string());
        }
        // ...and how: each sampler's first word (its filters, a6xx TEX_SAMP_0), in hex
        for (size_t i = 0; i < fsBindings.samplers.size(); i++) {
            const Sampler* sm = fsBindings.samplers[i];
            if (sm == nullptr) continue;
            char w[40];
            snprintf(w, sizeof w, " s%zu:%x", i, sm->words[0]);
            dt.name += w;
        }
        dt.pass = profiled_.empty() ? 0 : uint32_t(profiled_.size() - 1);
        render::drawArea(pass, d, dt.area);
        if (timed) dt.slot = int32_t(timedDraws_++);
        drawsProfiled_.push_back(dt);
        if (timed) drawStamp(uint32_t(2 * dt.slot));
    }
    if (open_->gmem && open_->grouped) {
        if (!staticsOk) open_->nonStatic = true;
        const StaticUse su{staticFound, &staticWords, &staticKey, staticHash};
        bool forgot = appendGrouped(into, body, staticsOk ? &su : nullptr);
        if (open_->dual) forgot = appendDeduped(open_->sysStream, bodySys, open_->regs) || forgot;
        if (forgot) staticKey.clear();
        std::swap(open_->staticKey, staticKey);
        keySpare = std::move(staticKey);
    } else if (options.dedupRegs && open_->options.dedupRegs) {
        bool forgot = appendDeduped(into, body, open_->gmem ? open_->bodyRegs : open_->regs);
        if (open_->dual) forgot = appendDeduped(open_->sysStream, bodySys, open_->regs) || forgot;
        if (forgot) staticKey.clear();
        std::swap(open_->staticKey, staticKey);
        keySpare = std::move(staticKey);
    } else {
        appendStream(into, body);
        if (open_->dual) appendStream(open_->sysStream, bodySys);
    }
    if (timed) drawStamp(uint32_t(2 * (timedDraws_ - 1) + 1));
    counts_.draws++;
    if ((profile_ || tuning_) && !profiled_.empty()) profiled_.back().draws++;
    useForDraw(program, d, *vsb, *fsb);
    return true;
}

// the buffers and textures a draw reads and writes, beside the pass's attachments: named for the submission and kept
void CommandBuffer::useForDraw(const Program& program, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings) {
    const Bindings *vsb = &vsBindings, *fsb = &fsBindings;
    // a stage with device buffers may write them (ldib's table is stib's): its whole table is used for writing
    for (const auto& [b, writes] : {std::pair<const Bindings*, bool>{vsb, program.vs.k.numSsbos != 0}, {fsb, program.fs.k.numSsbos != 0}}) {
        for (const Binding& x : b->buffers) {
            if (x.buffer != nullptr) {
                use(*x.buffer, writes);
            }
        }
    }
    if (d.indexBuffer != nullptr) {
        use(*d.indexBuffer, false);
    }
    if (d.indirect != nullptr) {
        use(*d.indirect, false);
    }
    if (d.visibilityMode != 0 && d.visibility != nullptr) {
        use(*d.visibility, true);   // the result word is written; the command buffer keeps the buffer until it is
    }
    // both stages' sampled textures: read, and alive until the GPU is done (the descriptors in the table point at them)
    for (const Bindings* b : {vsb, fsb}) {
        for (const Texture* t : b->textures) {
            if (t != nullptr) {
                use(*t->buffer(), false);
                keep(t->buffer());
            }
        }
    }
}

bool CommandBuffer::drawOnProcessor(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings) {
    std::string why;
    bool opened = false;
    if (!recorder_->draw(program, pass, d, vsBindings, fsBindings, &opened, &why)) return refuseWork(why);
    if (opened) {
        counts_.passes++;
        useAttachments(pass);
    }
    counts_.draws++;
    useForDraw(program, d, vsBindings, fsBindings);
    return true;
}

bool CommandBuffer::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                         const render::Options& options) {
    // A compressed texture's rows are its truth (Texture::staging): a copy reads them and writes them, and a draw that
    // samples it after one wrote copies them into the compressed layout first (freshen)
    if (src.staging() != nullptr || dst.staging() != nullptr) {
        const bool ok = blitInto(src.staging() != nullptr ? *src.staging() : src, srcLevel, s, dst.staging() != nullptr ? *dst.staging() : dst, dstLevel, d,
                                 linear, options);
        if (ok && dst.staging() != nullptr) dst.markStale();
        return ok;
    }
    return blitInto(src, srcLevel, s, dst, dstLevel, d, linear, options);
}

// the textures' compressed copies in, for a draw or a dispatch about to sample them (Texture::staging): each one whose
// rows changed since the last copy, by the 2D engine, in a pass of its own before the work's
bool CommandBuffer::freshen(const Bindings& b, const render::Options& options) {
    for (const Texture* t : b.textures) {
        if (t == nullptr || t->staging() == nullptr || !t->takeStale()) continue;
        const render::BlitRect all{0, 0, t->width(), t->height()};
        if (!blitInto(*t->staging(), 0, all, *t, 0, all, false, options)) {
            t->markStale();
            return false;
        }
    }
    return true;
}

bool CommandBuffer::blitInto(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                             const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("blit after commit");
    }
    closePass(true);   // the copy reads what the draws before it wrote: their pass's tail first
    std::string why;
    // A copy of a level onto itself. Metal leaves it to the GPU, and an Apple GPU does it -- VectorKit (MapKit's snapshot
    // service) copies its glyph textures onto themselves, in place and shifted by part of their width. The rectangle onto
    // itself is nothing to do; overlapping ones go through a texture of their own, so the result is that of a memmove.
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        const TextureLevel L = src.level(srcLevel);
        if (uint64_t(s.x) + s.w > L.width || uint64_t(s.y) + s.h > L.height || uint64_t(d.x) + d.w > L.width || uint64_t(d.y) + d.h > L.height) {
            return fail("a copy within one level whose rectangles fall outside it");
        }
        if (s.x == d.x && s.y == d.y && s.w == d.w && s.h == d.h && options.rotate2d == 0) {
            return true;
        }
        TextureDesc between;
        between.format = src.format();
        between.width = s.w;
        between.height = s.h;
        std::shared_ptr<Texture> t = Texture::make(queue_.gpu(), between, &why);
        if (t == nullptr) {
            return fail("no texture to copy an overlapping rectangle through: " + why);
        }
        keep(t->buffer());
        render::Options asItIs = options;      // (turned once, on its way back)
        asItIs.rotate2d = 0;
        return blit(src, srcLevel, s, *t, 0, render::BlitRect{0, 0, s.w, s.h}, false, asItIs) &&
               blit(*t, 0, render::BlitRect{0, 0, s.w, s.h}, dst, dstLevel, d, linear, options);
    }
    if (recorder_ != nullptr) {
        if (!recorder_->blit(src, srcLevel, s, dst, dstLevel, d, linear, options.rotate2d, &why)) return refuseWork(why);
        counts_.copies++;
        use(*src.buffer(), false);
        use(*dst.buffer(), true);
        keep(src.buffer());
        keep(dst.buffer());
        return true;
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the copy's table: ") + why);
    }
    static thread_local pm4::Stream added;
    added.clear();
    if (!render::encodeBlit(added, src, srcLevel, s, dst, dstLevel, d, linear, table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.copies++;
    stampStart(kPassCopy, d.w, d.h);
    appendStream(stream_, added);
    stampEnd();
    use(*src.buffer(), false);
    use(*dst.buffer(), true);
    keep(src.buffer());
    keep(dst.buffer());
    return true;
}

bool CommandBuffer::generateMipmaps(const Texture& t, const render::Options& options) {
    // an array's or a cube's levels are every layer's: level by level, slice by slice, each (level, slice) the one-level
    // 2D view of it -- the blit addresses a level of slice 0 only
    const bool layered = t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray;
    if (layered && t.depth() > 1 && t.levels() > 1) {
        std::shared_ptr<Texture> self = Texture::byResourceId(t.resourceId());
        if (self == nullptr) return fail("generateMipmaps of a texture the registry does not know");
        for (uint32_t z = 0; z < t.depth(); z++) {
            for (uint32_t l = 1; l < t.levels(); l++) {
                std::string why;
                std::shared_ptr<Texture> a = Texture::view(self, t.format(), TextureType::k2D, l - 1, 1, z, 1, &why);
                std::shared_ptr<Texture> b = a != nullptr ? Texture::view(self, t.format(), TextureType::k2D, l, 1, z, 1, &why) : nullptr;
                if (b == nullptr) return fail("generateMipmaps of slice " + std::to_string(z) + ": " + why);
                keepAlive(a);
                keepAlive(b);
                if (!blit(*a, 0, render::BlitRect{0, 0, a->width(), a->height()}, *b, 0, render::BlitRect{0, 0, b->width(), b->height()}, true, options)) {
                    return false;
                }
            }
        }
        return true;
    }
    for (uint32_t l = 1; l < t.levels(); l++) {
        const TextureLevel a = t.level(l - 1), b = t.level(l);
        if (!blit(t, l - 1, render::BlitRect{0, 0, a.width, a.height}, t, l, render::BlitRect{0, 0, b.width, b.height}, true, options)) {
            return false;
        }
    }
    return true;
}

// every attachment of a pass, used for writing and kept until completion
void CommandBuffer::useAttachments(const RenderPass& pass) {
    for (const Texture* t : {pass.color0, pass.depth}) {
        if (t == nullptr) continue;
        use(*t->buffer(), true);
        keep(t->buffer());
    }
    for (const ColorAttachment& a : pass.more) {
        if (a.texture == nullptr) continue;
        use(*a.texture->buffer(), true);
        keep(a.texture->buffer());
    }
    // (the processor resolves as a pass ends; a GPU's resolve is a copy after it, which names its own textures)
    for (uint32_t i = 0; i < kMaxColorOutputs && recorder_ != nullptr; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        if (a.texture == nullptr || a.resolve == nullptr) continue;
        use(*a.resolve->buffer(), true);
        keep(a.resolve->buffer());
    }
}

// the open pass's tail: what puts its colour and depth in memory, before anything else is recorded or the buffer runs
bool CommandBuffer::append(CommandBuffer& other) {
    if (status_ > kEnqueued || other.status_ > kEnqueued) {
        return fail("append after commit");
    }
    if (!other.error_.empty()) {
        return fail(other.error_);
    }
    closePass(true);         // each pass ends in its own stream: nothing of this one's continues into the other's
    other.closePass(true);
    if (recorder_ != nullptr && other.recorder_ != nullptr) recorder_->append(*other.recorder_);
    appendStream(stream_, other.stream_);
    other.stream_ = pm4::Stream{};
    for (const BoUse& u : other.uses_) {
        const size_t h = (reinterpret_cast<uintptr_t>(u.bo) >> 5) & (kUseHash - 1);
        UseSlot& s = useHash_[h];
        if (s.bo == u.bo && s.idx < uses_.size() && uses_[s.idx].bo == u.bo) {
            if (u.write) uses_[s.idx].write = true;
        } else {
            s.bo = u.bo;
            s.idx = static_cast<uint32_t>(uses_.size());
            uses_.push_back(u);
        }
    }
    kept_.insert(kept_.end(), other.kept_.begin(), other.kept_.end());
    keptAny_.insert(keptAny_.end(), other.keptAny_.begin(), other.keptAny_.end());
    // (its tables and uploads are this one's to give back; what OTHER records from here on names its own anew)
    slabs_.insert(slabs_.end(), other.slabs_.begin(), other.slabs_.end());
    other.slabs_.clear();
    other.slab_.reset();
    other.groupSlab_.reset();
    other.uploaded_.clear();
    other.clearCaches();
    other.uses_.clear();
    other.kept_.clear();
    other.keptAny_.clear();
    counts_.passes += other.counts_.passes;
    counts_.draws += other.counts_.draws;
    counts_.dispatches += other.counts_.dispatches;
    counts_.copies += other.counts_.copies;
    counts_.clears += other.counts_.clears;
    counts_.gmemPasses += other.counts_.gmemPasses;
    counts_.binnedPasses += other.counts_.binnedPasses;
    counts_.tiles += other.counts_.tiles;
    other.counts_ = Counts{};
    return true;
}

void CommandBuffer::closePass(bool flushCache) {
    if (open_ == nullptr) {
        if (flushCache && (!dirtyCcu_.empty() || needEndCcuFlush_)) {
            Piece tbl;
            std::string why;
            if (!piece(render::kTableBytes, &tbl, &why, false)) {
                fail(std::string("no memory for deferred CCU flush: ") + why);
                return;
            }
            render::flushCcu(stream_, tbl.gpuAddress(), true);
            dirtyCcu_.clear();
            needEndCcuFlush_ = false;
        }
        return;
    }
    const uint32_t weight = gmemWeight(open_->draws, open_->fetches);
    if ((profile_ || tuning_) && !profiled_.empty()) {
        profiled_.back().fetches = open_->fetches;
        profiled_.back().barriers = open_->barriers;
    }
    if (open_->kind != 0) queue_.noteDraws(open_->kind, open_->ordinal, weight);
    // Tag completion timing under the pass's actual closed draw tier instead of the previous frame's tier guess.
    if (open_->kind != 0 && open_->tuneIdx < profiled_.size() && profiled_[open_->tuneIdx].tuneKey != 0 &&
        gmemMinDraws_ != 0 && !(gmemOff_ & kGmemByDrawsAlone)) {
        const uint32_t actualTier = weight <= 2 ? 0 : weight < 12 ? 1 : weight < 36 ? 2 : 3;
        profiled_[open_->tuneIdx].tuneKey =
            (open_->kind * 0x100000001b3ull ^ (uint64_t(open_->ordinal) << 10 | uint64_t(actualTier) << 8 | 0xa5)) | 1;
    }
    // what it touched, for its like's GMEM next time (gmemPlan's LIKELY): known of a pass drawn for tiles, either way
    if (open_->kind != 0 && open_->gmem) {
        queue_.noteTouched(open_->kind, open_->ordinal, open_->written | open_->read | open_->clears | open_->missed);
        if (open_->read != 0) queue_.noteRead(open_->kind, open_->ordinal, open_->read);
    }
    const uint32_t effMinClose = (open_->pass.color0 != nullptr && open_->pass.color0->width() >= 512 &&
                                  open_->pass.color0->height() >= 512 && !(gmemOff_ & kGmemAlwaysDual))
                                     ? (open_->plan.tiles() <= 16 ? std::min(gmemMinDraws_, 10u)
                                                                   : open_->plan.tiles() <= 38 ? std::min(gmemMinDraws_, 12u) : gmemMinDraws_)
                                     : gmemMinDraws_;
    if (open_->dual) {
        // recorded both ways: tiles for a pass of enough draws (gmemWeight), else the sysmem words, head and all
        if (weight >= effMinClose || open_->plan.samples > 1 || open_->promoted) {
            appendStream(stream_, open_->headGmem);
        } else {
            appendStream(stream_, open_->sysStream);
            open_->gmem = false;
            if ((profile_ || tuning_) && !profiled_.empty()) {
                profiled_.back().sysmemWhy = std::to_string(open_->draws) + " draws" +
                                             (open_->fetches ? " (" + std::to_string(open_->fetches) + " fetching, weighing " + std::to_string(weight) + ")" : "") +
                                             ", fewer than metal_gmem_draws=" + std::to_string(gmemMinDraws_);
            }
        }
        open_->dual = false;
    }
    if (open_->gmem && open_->bodies.size() != 0) {
        Piece ib;
        std::string why;
        const std::vector<uint32_t>& w = open_->bodies.words();
        if (!piece(4 * w.size(), &ib, &why)) {
            // (the draws were encoded for tiles: they cannot run in sysmem instead)
            retirePass();
            fail(std::string("no memory for a GMEM pass's draws: ") + why);
            return;
        }
        std::memcpy(ib.contents(), w.data(), 4 * w.size());
        // The tiles over the render area alone, and of the attachments only those the draws touch: one they neither
        // write nor read keeps its memory as it is. A touched one is loaded unless its load action is DontCare and the
        // area's granules stay above its last row (below it the store would put back what it never loaded into the
        // rows of the next layer or level; CoreAnimation's second screen, DontCare, is 2436 rows, a multiple of 4).
        render::GmemPlan plan = open_->plan;
        const auto [W, H] = render::windowOf(open_->pass);
        // (a Clear in the tiles clears what they cover: a pass that clears so is tiled over the whole window, as the
        // fill it stands in for covers it -- over the draws' area alone the rest kept its old pixels, probe "a Clear in
        // the tiles": 1224468 of them)
        // (and of GMEM only the attachments the tiles touch take a share: CoreAnimation's passes after its main one keep
        // the RGBA16Float screen and the path mask attached and draw into the first screen alone, in 56 bins where 14 do)
        // (a multisample attachment with a resolveTexture is resolved whether the draws touched it or not: it has a bin)
        uint32_t resolving = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const Texture* r = i == 0 ? open_->pass.resolve : open_->pass.more[i - 1].resolve;
            if (t != nullptr && r != nullptr) resolving |= 1u << i;
        }
        const uint32_t touched = (gmemOff_ & kGmemEveryAttachment) ? ~0u : (open_->written | open_->read | open_->clears | resolving);
        const bool shared = !(gmemOff_ & kGmemNoShare) && render::gmemShare(&plan, touched);
        if (open_->area[0] <= open_->area[2] && open_->area[1] <= open_->area[3] && !(gmemOff_ & kGmemWholeArea) && open_->clears == 0) {
            render::gmemTiles(&plan, open_->area);
        } else if (shared) {
            const uint32_t whole[4] = {0, 0, W - 1, H - 1};
            render::gmemTiles(&plan, whole);
        }
        // (past the right edge the granules land in the row's own padding, which gmemPlan saw the pitch hold; only the
        // rows past the bottom may be another layer's or level's)
        const bool inside = render::alignUp(plan.area[3] + 1, a6xx::kGmemAlignH) <= H;
        uint32_t load = 0, store = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const bool every = (gmemOff_ & kGmemEveryAttachment) != 0;
            const bool cleared = (open_->clears >> i) & 1;   // (cleared in the tiles: stored though no draw wrote it)
            if (t == nullptr || (!every && !cleared && (((open_->written | open_->read | resolving) >> i) & 1) == 0)) continue;
            const LoadAction la = i == 0 ? open_->pass.load : open_->pass.more[i - 1].load;
            const StoreAction sa = i == 0 ? open_->pass.store : open_->pass.more[i - 1].store;
            // (a Load of undefined memory loads nothing, as DontCare: Buffer::discarded)
            const bool undefinedLoad = la == LoadAction::kLoad && ((open_->undefined >> i) & 1) != 0;
            if (!cleared && (every || !((la == LoadAction::kDontCare || undefinedLoad) && inside))) load |= 1u << i;
            if ((every || cleared || ((open_->written >> i) & 1)) && (sa != StoreAction::kDontCare || open_->goesOn)) store |= 1u << i;
        }
        // Binned only with the grid's corner at the window's: the hardware bins the binning pass's primitives on a grid from
        // the window's corner, and a pass tiled over its render area alone (gmemTiles: the corner at the area's, aligned
        // down) would give each tile the visibility of a bin somewhere else on the screen -- on the phone the low-battery
        // alert left out of most frames while a finger moved on it. Such a pass draws every draw in its few tiles: its
        // draws' USE_VISIBILITY is ignored under CP_SET_VISIBILITY_OVERRIDE 1.
        uint64_t vsc = 0;
        if ((open_->options.gmemBinning || gmemBinning_) && queue_.binningOk() && plan.x0 == 0 && plan.y0 == 0) {
            std::shared_ptr<Buffer> v = queue_.vscBuffer(&why);
            if (v == nullptr) {
                retirePass();
                fail(std::string("no memory for the visibility streams: ") + why);
                return;
            }
            use(*v, true);
            keep(v);
            vsc = v->gpuAddress();
        }
        pm4::Stream tiles;
        render::Options tileOptions = open_->options;
        if (gmemOff_ & kGmemUncondLoadStore) tileOptions.gmemCondLoadStore = false;
        if (gmemOff_ & kGmemUncondDraws) tileOptions.gmemCondDraws = false;
        tileOptions.gmemGrouped = open_->grouped;
        if (gmemOff_ & kGmemGroupsNoCtrlReset) tileOptions.gmemGroupedNoCtrlReset = true;
        // (the draws as IB2s of whole packets that IB_SIZE's 20 bits can count: a pass of some thousands of draws is more
        // than 2^20 words, which one IB2 ran modulo 2^20)
        std::vector<std::pair<uint64_t, uint32_t>> bodies;
        for (const auto& [first, words] : pm4::ibRuns(w)) bodies.emplace_back(ib.gpuAddress() + 4ull * first, words);
        render::encodeGmem(tiles, open_->pass, plan, bodies, open_->table, tileOptions, load, store, open_->read != 0,
                           open_->clears, open_->clearWords, vsc, resolving);
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* r = i == 0 ? open_->pass.resolve : open_->pass.more[i - 1].resolve;
            if ((resolving >> i) & 1) {
                use(*r->buffer(), true);
                keep(r->buffer());
            }
        }
        appendStream(stream_, tiles);
        // the GPU-only attachments the tiles touched and did not store: undefined now (Buffer::discarded)
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            if (t != nullptr && (((open_->written | open_->read | open_->clears | resolving) >> i) & 1) != 0 && ((store >> i) & 1) == 0) t->buffer()->setDiscarded(true);
        }
        counts_.gmemPasses++;
        if (vsc != 0) counts_.binnedPasses++;
        counts_.tiles += plan.tiles();
        if ((profile_ || tuning_) && !profiled_.empty()) {
            profiled_.back().tiles = plan.tiles();
            uint8_t attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= (i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture) != nullptr ? 1u << i : 0u;
            profiled_.back().attached = attached;
            profiled_.back().touched = uint8_t(open_->written | open_->read);
        }
    }
    const bool deferEnd = !flushCache && !open_->wroteSsbo && open_->pass.depth == nullptr && open_->pass.stencil == nullptr &&
                          open_->options.tailCcuFlush && !open_->options.tailRbDone && !open_->options.tailDepthFlush;
    if (deferEnd) {
        if (!open_->gmem) {
            if (open_->pass.color0 != nullptr) dirtyCcu_.push_back(open_->pass.color0->buffer().get());
            for (uint32_t i = 0; i < kMaxColorOutputs - 1; i++) {
                if (open_->pass.more[i].texture != nullptr) dirtyCcu_.push_back(open_->pass.more[i].texture->buffer().get());
            }
        }
        needEndCcuFlush_ = true;
    } else {
        static thread_local pm4::Stream tail;
        tail.clear();
        render::Options endOpts = open_->options;
        if (!flushCache && !open_->wroteSsbo) endOpts.tailCacheFlush = false;
        render::encodeEnd(tail, open_->pass, open_->table, endOpts);
        appendStream(stream_, tail);
        if (endOpts.tailCcuFlush) {
            dirtyCcu_.clear();
            needEndCcuFlush_ = false;
        }
    }
    stampEnd();
    // A pass drawn in sysmem has its samples in memory: its resolves are the 2D engine's, after it (as the plug-in's
    // copy at -endEncoding was), each pixel's samples averaged into the resolveTexture
    const bool tiled = open_->gmem;
    const RenderPass done = open_->pass;
    retirePass();
    if (tiled) {
        hwInited_ = false;
        ccuSysmem_ = false;
    }
    for (uint32_t i = 0; !tiled && i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(done, i);
        if (a.texture == nullptr || a.resolve == nullptr) continue;
        const uint32_t w = a.texture->level(a.level).width, h = a.texture->level(a.level).height;
        if (!blit(*a.texture, a.level, render::BlitRect{0, 0, w, h}, *a.resolve, a.resolveLevel, render::BlitRect{0, 0, w, h}, false)) return;
    }
}

/*
 * Passes' records kept between command buffers, with the memory of their streams, shadows and draw-state groups.
 * CoreAnimation makes a command buffer a frame: each frame's first pass was a new record whose streams grew from
 * nothing -- every doubling a copy, every large free a madvise --, and every pass's groups were freed and grown again:
 * the growing and copying were a fifth of backboardd's draw calls while Control Center opened (metal_fps=sample, smp2,
 * 28.11). Any thread's (a command buffer may be destroyed on the one its completion came on), a few at most. The
 * record's type is private to CommandBuffer: kept here as an address and the function that deletes it (command.cpp's
 * ~CommandBuffer gives its last one back).
 */
namespace sparepass {
namespace {
struct Kept {
    std::mutex lock;
    std::vector<std::pair<void*, void (*)(void*)>> kept;
};
Kept& kept() {
    static Kept* k = new Kept;   // (never destroyed: a thread may give one back as the process exits)
    return *k;
}
constexpr size_t kMost = 4;
}  // namespace

void* take() {
    Kept& k = kept();
    std::lock_guard<std::mutex> g(k.lock);
    if (k.kept.empty()) return nullptr;
    void* p = k.kept.back().first;
    k.kept.pop_back();
    return p;
}

void give(void* p, void (*destroy)(void*)) {
    if (p == nullptr) return;
    Kept& k = kept();
    {
        std::lock_guard<std::mutex> g(k.lock);
        if (k.kept.size() < kMost) {
            k.kept.emplace_back(p, destroy);
            return;
        }
    }
    destroy(p);
}
}  // namespace sparepass

std::unique_ptr<CommandBuffer::OpenPass> CommandBuffer::takePass() {
    if (sparePass_ != nullptr) return std::move(sparePass_);
    if (void* p = sparepass::take()) return std::unique_ptr<OpenPass>(static_cast<OpenPass*>(p));
    return std::make_unique<OpenPass>();
}

// the closed pass's record back to what a new one is, but for the memory of its streams and shadows (takePass)
void CommandBuffer::retirePass() {
    if (open_ == nullptr) return;
    OpenPass& p = *open_;
    pm4::Stream bodies = std::move(p.bodies), sys = std::move(p.sysStream), head = std::move(p.headGmem);
    RegShadow regs = std::move(p.regs), bodyRegs = std::move(p.bodyRegs);
    std::vector<uint8_t> key = std::move(p.staticKey);
    OpenPass::DrawGroup groups[OpenPass::kDrawGroups];
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) groups[g] = std::move(p.groups[g]);
    p = OpenPass{};
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        OpenPass::DrawGroup& G = groups[g];
        G.regs.clear();
        G.values.clear();
        G.last.clear();
        G.lastSeg.clear();
        G.hint = 0;
        p.groups[g] = std::move(G);
    }
    bodies.clear();
    sys.clear();
    head.clear();
    regs.clear();
    bodyRegs.clear();
    key.clear();
    p.bodies = std::move(bodies);
    p.sysStream = std::move(sys);
    p.headGmem = std::move(head);
    p.regs = std::move(regs);
    p.bodyRegs = std::move(bodyRegs);
    p.staticKey = std::move(key);
    sparePass_ = std::move(open_);
}

bool CommandBuffer::clear(const RenderPass& pass, const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("clear after commit");
    }
    closePass(true);
    std::string why;
    if (recorder_ != nullptr) {
        if (!recorder_->clear(pass, &why)) return refuseWork(why);
        counts_.clears++;
        useAttachments(pass);
        return true;
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the pass's table: ") + why);
    }
    static thread_local pm4::Stream added;
    added.clear();
    render::Options passOpts = options;
    if (hwInited_) passOpts.batchQuick = true;
    if (ccuSysmem_) passOpts.ccuCntl = false;
    if (!render::encodeClear(added, pass, table.gpuAddress(), table.contents(), &why, passOpts)) {
        return refuseWork(why);
    }
    hwInited_ = true;
    ccuSysmem_ = true;
    counts_.clears++;
    {
        const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
        stampStart(kPassClear, first ? first->width() : 0, first ? first->height() : 0);
    }
    appendStream(stream_, added);
    stampEnd();
    useAttachments(pass);
    // (a pass that only clears resolves as one that draws: its samples, the clear colour, into the resolveTexture)
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        if (a.texture == nullptr || a.resolve == nullptr) continue;
        const uint32_t w = a.texture->level(a.level).width, h = a.texture->level(a.level).height;
        if (!blit(*a.texture, a.level, render::BlitRect{0, 0, w, h}, *a.resolve, a.resolveLevel, render::BlitRect{0, 0, w, h}, false)) return false;
    }
    return true;
}

}  // namespace arcturus::engine

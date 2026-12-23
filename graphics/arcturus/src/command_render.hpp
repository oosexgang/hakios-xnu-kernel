// What command_render.cpp and its neighbours ask of each other: render_pass.cpp for what a pass in a command buffer needs
// beside its draws, command.cpp and the C interface for what command_render.cpp keeps.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "arcturus-engine/command.hpp"
#include "arcturus-engine/pm4.hpp"

namespace arcturus::engine {

namespace render {
// render_pass.cpp's: what a pass's start leaves in the registers, into REGS, for its draws not to write it again
void seedBatchStaticRegs(CommandBuffer::RegShadow& regs, const Options& o);
// ... and the colour cache written out between two passes, everything's with CACHEFLUSH
void flushCcu(pm4::Stream& stream, uint64_t table, bool cacheFlush);
}  // namespace render

// a pass of its own onto the buffer's stream
void appendStream(pm4::Stream& to, const pm4::Stream& from);

// passes' records kept between command buffers
namespace sparepass {
void* take();
void give(void* p, void (*destroy)(void*));
}  // namespace sparepass

// what the draws of tiled passes cost (command_render.cpp says what each counts)
namespace drawstats {
extern std::atomic<uint64_t> draws, wordsIn, regPackets, regPacketsKept, regsHeld, hintMisses, groupsSeen, groupsSameSeg, groupsSameContent,
    groupsBuilt, wordsToGpu, joined, contentWords;
extern std::atomic<uint64_t> builtBy[8], wordsBy[8], segWordsBy[8];
extern std::atomic<uint64_t> staticOverlap;
extern std::atomic<uint64_t> staticChecked, staticMismatch;
extern std::mutex staticMismatchLock;
extern std::string staticMismatchFirst;
extern uint32_t changed[0x10000], loads[256];
}  // namespace drawstats

}  // namespace arcturus::engine

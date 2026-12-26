#include "adreno/pm4.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace arcturus::engine::pm4 {

Header decode(uint32_t word) {
    Header h;
    switch (word >> 28) {
    case 4:
        h.count = word & 0x7f;
        h.reg = (word >> 8) & 0x3ffff;
        if (((word >> 7) & 1) == oddParity(h.count) && ((word >> 27) & 1) == oddParity(h.reg)) {
            h.kind = Header::kRegisters;
        }
        break;
    case 7:
        h.count = word & 0x3fff;
        h.opcode = (word >> 16) & 0x7f;
        if (((word >> 15) & 1) == oddParity(h.count) && ((word >> 23) & 1) == oddParity(h.opcode)) {
            h.kind = Header::kCommand;
        }
        break;
    default:
        break;
    }
    return h;
}

std::vector<std::pair<uint32_t, uint32_t>> ibRunsCpp(const std::vector<uint32_t>& words, uint32_t max) {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    uint32_t start = 0;
    for (size_t i = 0; i < words.size();) {
        const size_t next = i + 1 + decode(words[i]).count;   // (a packet is at most 1 + kMaxType7Count words, far below MAX)
        if (next - start > max) {
            runs.emplace_back(start, uint32_t(i - start));
            start = uint32_t(i);
        }
        i = next;
    }
    if (start < words.size()) runs.emplace_back(start, uint32_t(words.size() - start));
    return runs;
}

void Stream::command(uint32_t opcode, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    words_.push_back(type7(opcode, count));
}

// (the words appended by hand: a draw's state is some hundred short register packets built and taken apart again by
// appendGrouped, and push_back then a range insert for each was a sixth of what encoding a draw cost)
// a header and its words at the end: room made once, the words copied in without being zeroed first (a resize's
// zeroes, then the copy over them, were a draw call's __bzero, smp2)
static inline void append(std::vector<uint32_t>& words, uint32_t header, const uint32_t* values, size_t n) {
    const size_t at = words.size();
    if (__builtin_expect(at + 1 + n > words.capacity(), 0)) words.reserve(std::max<size_t>(512, std::max(2 * words.capacity(), at + 1 + n)));
    words.push_back(header);
    if (n == 1) {
        words.push_back(values[0]);
    } else if (n == 2) {
        words.push_back(values[0]);
        words.push_back(values[1]);
    } else if (n != 0) {
        words.insert(words.end(), values, values + n);
    }
}

void Stream::registers(uint32_t reg, const uint32_t* values, uint32_t count) {
    // more than a header can count goes as several packets, each starting where the one before stopped
    ready();
    while (count > 0) {
        uint32_t n = count < kMaxType4Count ? count : kMaxType4Count;
        append(words_, type4(reg, n), values, n);
        reg += n;
        values += n;
        count -= n;
    }
}

void Stream::nop(uint32_t words) {
    command(kNop, words);
    words_.insert(words_.end(), words, 0u);
}

uint32_t Stream::dropDraws(size_t from) {
    uint32_t dropped = 0;

    for (size_t at = from; at < words_.size();) {
        const uint32_t word = words_[at];
        const bool registers = (word >> 28) == 4;
        const uint32_t count = registers ? word & 0x7f : word & 0x3fff, opcode = (word >> 16) & 0x7f;

        if (!registers && (opcode == kDrawIndxOffset || opcode == kDrawIndirectMulti)) {
            words_[at] = type7(kNop, count);
            dropped++;
        }
        at += 1 + count;
    }
    return dropped;
}

void Stream::waitForIdle() { command(kWaitForIdle, 0); }
void Stream::waitMemWrites() { command(kWaitMemWrites, 0); }
void Stream::waitForMe() { command(kWaitForMe, 0); }

void Stream::memWrite(uint64_t a, const uint32_t* values, uint32_t count) {
    while (count > 0) {
        uint32_t n = count < kMaxType7Count - 2 ? count : kMaxType7Count - 2;
        command(kMemWrite, 2 + n);
        address(a);
        words_.insert(words_.end(), values, values + n);
        a += 4ull * n;
        values += n;
        count -= n;
    }
}

void Stream::memcpy(uint64_t destination, uint64_t source, uint32_t words) {
    command(kMemcpy, 5);
    words_.push_back(words);
    address(source);
    address(destination);
}

void Stream::indirect(uint64_t a, uint32_t words) {
    command(kIndirectBuffer, 3);
    address(a);
    words_.push_back(words);
}

void Stream::packet(uint32_t opcode, const uint32_t* words, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    append(words_, type7(opcode, count), words, count);
}

}  // namespace arcturus::engine::pm4

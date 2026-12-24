// What a command buffer records between its passes: copies and fills of buffers, copies between textures, the mip chains
// made by them (an MTLBlitCommandEncoder's work). render_pass.cpp has the 2D engine's packets.
//
// SPDX-License-Identifier: MIT
#include "arcturus-engine/command.hpp"

#include <algorithm>
#include <cstring>

#include "arcturus-engine/cpu.hpp"
#include "arcturus-engine/texture.hpp"
#include "command_render.hpp"

namespace arcturus::engine {

namespace {
constexpr uint32_t kFillHead = 64;                 // words written by CP_MEM_WRITE before the copies double them
// The most one CP_MEMCPY moves. On the phone (27 October) 125 000 words in one packet took 4.2 ms, and 4 Mi words (16 MB)
// in one packet hung the GPU ("no answer" from the kernel's driver, and the system after it). Cut into packets of this
// size, each waited for before the next, the same copy is a row of small ones.
constexpr uint32_t kMemcpyMax = 64 * 1024;
}  // namespace

// LENGTH bytes at address FROM copied to TO by the 2D engine, a pass of its own: where either is no whole number of words
bool CommandBuffer::bytes(uint64_t from, uint64_t to, uint64_t length) {
    std::string why;
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail("no memory for the copy's table: " + why);
    }
    pm4::Stream added;
    render::encodeBytes(added, from, to, length, table.gpuAddress(), table.contents());
    appendStream(stream_, added);
    return true;
}

bool CommandBuffer::copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) {
    closePass(true);
    if (status_ > kEnqueued) {
        return fail("copy after commit");
    }
    if (fromOffset > from.length() || length > from.length() - fromOffset || toOffset > to.length() ||
        length > to.length() - toOffset) {
        return fail("copy outside a buffer");
    }
    if (length == 0) {
        return true;
    }
    if (recorder_ != nullptr) {
        recorder_->copy(from, fromOffset, to, toOffset, length);
        use(from, false);
        use(to, true);
        return true;
    }
    if (fromOffset % 4 || toOffset % 4 || length % 4) {
        // the command processor moves words; a copy of bytes goes through the 2D engine instead (a pass of its own).
        // MapKit's snapshot service copies rows of 2 bytes into its textures.
        if (!bytes(from.gpuAddress() + fromOffset, to.gpuAddress() + toOffset, length)) return false;
        use(from, false);
        use(to, true);
        return true;
    }
    uint64_t words = length / 4, done = 0;
    while (done < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(words - done, kMemcpyMax));
        stream_.memcpy(to.gpuAddress() + toOffset + 4 * done, from.gpuAddress() + fromOffset + 4 * done, n);
        // what comes after may read what this wrote: the copy lands before the next packet is taken
        stream_.waitMemWrites();
        stream_.waitForMe();
        done += n;
    }
    use(from, false);
    use(to, true);
    return true;
}

bool CommandBuffer::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    closePass(true);
    if (status_ > kEnqueued) {
        return fail("fill after commit");
    }
    if (offset > b.length() || length > b.length() - offset) {
        return fail("fill outside the buffer");
    }
    if (length == 0) {
        return true;
    }
    if (recorder_ != nullptr) {
        recorder_->fill(b, offset, length, value);
        use(b, true);
        return true;
    }
    const uint32_t word = uint32_t(value) * 0x01010101u;
    // The command processor writes words. The bytes before the first whole one and past the last, or all of a range that
    // holds none, are copied by the 2D engine (as copy()'s are) out of a word of them. A Mac's Metal wants both numbers
    // multiples of 4, iOS's does not.
    const uint64_t before = std::min<uint64_t>((4 - offset % 4) % 4, length), after = (length - before) % 4;
    if (before != 0 || after != 0) {
        std::string why;
        Piece source;
        if (!piece(4, &source, &why)) return fail("no memory for the fill's bytes: " + why);
        memcpy(source.contents(), &word, 4);
        for (const auto& [at, n] : {std::pair<uint64_t, uint64_t>{offset, before}, {offset + length - after, after}}) {
            if (n != 0 && !bytes(source.gpuAddress(), b.gpuAddress() + at, n)) return false;
        }
        use(b, true);
    }
    uint64_t words = (length - before - after) / 4, base = b.gpuAddress() + offset + before;
    if (words == 0) {
        return true;
    }
    // the first words written as they are, ...
    uint32_t head = uint32_t(std::min<uint64_t>(words, kFillHead));
    std::vector<uint32_t> pattern(head, word);
    stream_.memWrite(base, pattern.data(), head);
    stream_.waitMemWrites();
    stream_.waitForMe();
    // ... and the rest copied from what is already filled, twice as much each time
    uint64_t have = head;
    while (have < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(std::min<uint64_t>(have, words - have), kMemcpyMax));
        stream_.memcpy(base + 4 * have, base, n);
        stream_.waitMemWrites();
        stream_.waitForMe();
        have += n;
    }
    use(b, true);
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
    if (&src == &dst && srcLevel == dstLevel && s.slice == d.slice && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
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
    // an array's or a cube's levels are every layer's
    for (uint32_t z = 0; z < t.slices(); z++) {
        for (uint32_t l = 1; l < t.levels(); l++) {
            const TextureLevel a = t.level(l - 1), b = t.level(l);
            if (!blit(t, l - 1, render::BlitRect{0, 0, a.width, a.height, z}, t, l, render::BlitRect{0, 0, b.width, b.height, z}, true, options)) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace arcturus::engine

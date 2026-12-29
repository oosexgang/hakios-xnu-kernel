/*
 * A processor's firmware as Qualcomm splits it (Linux: drivers/soc/qcom/mdt_loader.c): a 32-bit ELF whose
 * header, table of segments and block of hashes and certificates are the file NAME.mdt, and whose loadable
 * segments are a file each, NAME.bNN for segment NN. The checks that a header is one, that a segment lies
 * in the memory reserved for the processor, and that the header file is nothing but those three parts:
 * once, for the drivers that hand an image to TrustZone (the audio DSP's, the Wi-Fi DSP's, the modem's). The files
 * come from a RAM disk: nothing here trusts a count, an address or a size in them. And a segment written into the
 * processor's memory, and read back.
 */
#ifndef DARWIN_MDT_H
#define DARWIN_MDT_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};
#define MDT_ELF_HEADER          52                              /* the ELF header; the table of segments follows it */
#define MDT_SEGMENT             32                              /* one entry of the table */
#define MDT_LOAD                1                               /* a segment's type: one that is loaded */
#define MDT_HASH(flags)         (((flags) >> 24 & 7) == 2)      /* the segment that is the block of hashes */

/*
 * How many segments the header file describes, when it is one: a 32-bit little-endian ELF whose table of
 * segments is where this file reads it (right after the ELF header, entries of 32 bytes: what TrustZone
 * reads is then what was checked here), at least three segments (the header, the hashes, something to load)
 * and at most `most', its table inside the file, the file no larger than `largest' (what the driver hands
 * TrustZone in one piece). 0 when it is not.
 */
static inline uint32_t
mdt_segment_count(const uint8_t *header, uint64_t size, uint32_t most, uint64_t largest)
{
	uint32_t count;

	if (header == NULL || size < MDT_ELF_HEADER + 3 * MDT_SEGMENT || size > largest ||
	    memcmp(header, "\177ELF\1\1", 6) != 0) {
		return 0;
	}
	if ((header[28] | header[29] << 8 | header[30] << 16 | (uint32_t)header[31] << 24) != MDT_ELF_HEADER ||
	    (header[42] | header[43] << 8) != MDT_SEGMENT) {
		return 0;                       /* (e_phoff, e_phentsize: a table elsewhere, or of other entries) */
	}
	count = header[44] | header[45] << 8;
	if (count < 3 || count > most || MDT_ELF_HEADER + (uint64_t)MDT_SEGMENT * count > size) {
		return 0;
	}
	return count;
}

/* Segment i of the table (i below the count above). */
static inline void
mdt_segment(const uint8_t *header, uint32_t i, struct elf_segment *segment)
{
	memcpy(segment, header + MDT_ELF_HEADER + MDT_SEGMENT * i, sizeof(*segment));
}

/* Is this a segment that is loaded (and not the block of hashes)? */
static inline bool
mdt_loaded(const struct elf_segment *segment)
{
	return segment->type == MDT_LOAD && !MDT_HASH(segment->flags) && segment->memory_size != 0;
}

/* Does a loaded segment lie wholly in the memory [base, base + size), with no more in its file than in memory? */
static inline bool
mdt_within(const struct elf_segment *segment, uint64_t base, uint64_t size)
{
	return segment->paddr >= base && segment->file_size <= segment->memory_size &&
	       (uint64_t)segment->paddr - base <= size && segment->memory_size <= size - ((uint64_t)segment->paddr - base);
}

/* Do two stretches of memory [a, a + a_size) and [b, b + b_size) not overlap? (one segment not loaded over another) */
static inline bool
mdt_apart(uint32_t a, uint32_t a_size, uint32_t b, uint32_t b_size)
{
	return (uint64_t)a + a_size <= b || (uint64_t)b + b_size <= a;
}

/*
 * Is the header file the ELF header, the table and the block of hashes, and nothing else: one segment of hashes
 * and only one, of some bytes, whose place in the file is right after the table, and the file ending with it?
 * `hashes': its size, or 0.
 */
static inline bool
mdt_header_whole(const uint8_t *header, uint32_t count, uint64_t size, uint32_t *hashes)
{
	struct elf_segment segment, found = { 0 };
	uint32_t seen = 0;

	for (uint32_t i = 0; i < count; i++) {
		mdt_segment(header, i, &segment);
		if (MDT_HASH(segment.flags)) {
			found = segment;
			seen++;
		}
	}
	*hashes = seen == 1 ? found.file_size : 0;
	/*
	 * The hashes right behind the headers in the .mdt, whatever offset the segment itself gives (a split image packs
	 * them so: the POCO X5 Pro's audio DSP says 0x1000 in its own ELF, and its .mdt has them at the headers' end), as
	 * Linux's qcom_mdt_read_metadata() takes them
	 */
	return seen == 1 && found.file_size != 0 &&
	       MDT_ELF_HEADER + (uint64_t)MDT_SEGMENT * count + found.file_size == size;
}

/* A segment to be loaded: where in the processor's memory, how much of it, and its file, which may be shorter. */
struct mdt_piece {
	uint32_t at;                            /* from the memory's beginning */
	uint32_t file_size, memory_size;
	const uint8_t *file;                    /* not read when file_size is 0 */
};

/* Eight bytes of a segment as they are to be in memory, from its byte `at' on: the file's, then zeroes. */
static inline uint64_t
mdt_piece_word(const struct mdt_piece *piece, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < piece->file_size; b++) {
		word |= (uint64_t)piece->file[at + b] << (8 * b);
	}
	return word;
}

/*
 * A segment written at its place in the processor's memory, which begins at `memory': words of eight where it begins on
 * one, bytes where it does not or at its end. What is behind the file's end is written as zeroes.
 */
static inline void
mdt_piece_put(volatile uint8_t *memory, const struct mdt_piece *piece)
{
	uint32_t i = 0;

	if ((piece->at & 7) == 0) {
		volatile uint64_t *to = (volatile uint64_t *)(uintptr_t)(memory + piece->at);

		for (; piece->memory_size - i >= 8; i += 8) {
			to[i / 8] = mdt_piece_word(piece, i);
		}
	}
	for (; i < piece->memory_size; i++) {
		memory[piece->at + i] = i < piece->file_size ? piece->file[i] : 0;
	}
}

/* ... and read back: how many words of eight (or bytes, where it is not written by words) differ. */
static inline uint64_t
mdt_piece_differs(const volatile uint8_t *memory, const struct mdt_piece *piece)
{
	uint64_t wrong = 0;
	uint32_t i = 0;

	if ((piece->at & 7) == 0) {
		const volatile uint64_t *from = (const volatile uint64_t *)(uintptr_t)(memory + piece->at);

		for (; piece->memory_size - i >= 8; i += 8) {
			wrong += from[i / 8] != mdt_piece_word(piece, i);
		}
	}
	for (; i < piece->memory_size; i++) {
		wrong += memory[piece->at + i] != (i < piece->file_size ? piece->file[i] : 0);
	}
	return wrong;
}

#endif /* DARWIN_MDT_H */

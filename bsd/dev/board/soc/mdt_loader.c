/*
 * A processor's firmware from its files to its start, through TrustZone (bsd/dev/board/soc/mdt_loader.h).
 */
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <sys/param.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>     /* the KMA flags and kmem_alloc() */
#include "kernel.h"
#include "mdt_loader.h"
#include "cache.h"
#include "scm.h"

#define MDT_RELOCATABLE         (1u << 27)      /* a segment's flag: the addresses count from the lowest, not from zero */
#define MDT_FOUR_KB             0xfffu          /* TrustZone's pages */

/* ---- the files ------------------------------------------------------------------------------------------------------ */

void
darwin_mdt_release_files(struct darwin_mdt_image *image)
{
	darwin_firmware_release(&image->header);
	darwin_firmware_release(&image->hashes_file);
	for (unsigned s = 0; s < image->segments; s++) {
		darwin_firmware_release(&image->segment[s].file);
	}
	image->hashes = NULL;
	image->hashes_size = 0;
	image->entries = 0;
	image->segments = 0;
}

/* The page TrustZone was given, once it has no more use for it. */
static void
mdt_metadata_release(struct darwin_mdt_image *image)
{
	if (image->metadata != 0) {
		kmem_free(kernel_map, image->metadata, PAGE_SIZE);
		image->metadata = 0;
	}
}

void
darwin_mdt_release(struct darwin_mdt_image *image)
{
	darwin_mdt_release_files(image);
	mdt_metadata_release(image);
	image->size = 0;
	image->placed = false;
}

/* The file of segment NUMBER, which has to be as long as the header says. */
static bool
mdt_segment_file(struct darwin_mdt_image *image, const char *root, const char *name, uint32_t number, uint32_t size,
    struct darwin_firmware *file)
{
	char path[128];

	snprintf(path, sizeof(path), "%s.b%02u", name, number);
	if (!darwin_firmware_read(file, root, path, MAX(image->memory_size, PAGE_SIZE))) {
		image->loud("%s: no firmware file %s: it is the phone's own, from its /vendor/firmware_mnt/image or /vendor/firmware\n",
		    image->who, path);
		return false;
	}
	if (file->size != size) {
		image->loud("%s: %s has %llu bytes, the header says %u\n", image->who, path, file->size, size);
		darwin_firmware_release(file);
		return false;
	}
	return true;
}

/*
 * The block of hashes and certificates, of which there is one. In a split image it is packed behind the table in the header's file, which
 * then ends with it; or it lies in that file where the table says; or it is a file of its own, as the segments are.
 */
static bool
mdt_hashes(struct darwin_mdt_image *image, const char *root, const char *name)
{
	const uint32_t table_end = MDT_ELF_HEADER + MDT_SEGMENT * image->entries;
	struct elf_segment segment = { 0 }, found = { 0 };
	uint32_t seen = 0, number = 0;

	for (uint32_t i = 0; i < image->entries; i++) {
		mdt_segment(image->header.data, i, &segment);
		if (MDT_HASH(segment.flags)) {
			found = segment;
			number = i;
			seen++;
		}
	}
	if (seen != 1 || found.file_size == 0 || found.file_size > PAGE_SIZE - table_end) {
		image->loud("%s: %s.mdt: %u segments of hashes, the last of %u bytes: not what TrustZone takes\n", image->who, name, seen,
		    found.file_size);
		return false;
	}
	if (table_end + (uint64_t)found.file_size == image->header.size) {
		image->hashes = image->header.data + table_end;
	} else if ((uint64_t)found.offset + found.file_size <= image->header.size) {
		image->hashes = image->header.data + found.offset;
	} else if (mdt_segment_file(image, root, name, number, found.file_size, &image->hashes_file)) {
		image->hashes = image->hashes_file.data;
	} else {
		return false;
	}
	image->hashes_size = found.file_size;
	return true;
}

/* The address of the image that goes at the memory's beginning: its lowest, if it may be moved, else the memory's own. */
static uint64_t
mdt_base(const struct darwin_mdt_image *image)
{
	uint32_t lowest = UINT32_MAX;
	bool relocatable = false;

	for (uint32_t i = 0; i < image->entries; i++) {
		struct elf_segment segment;

		mdt_segment(image->header.data, i, &segment);
		if (mdt_loaded(&segment)) {
			relocatable |= (segment.flags & MDT_RELOCATABLE) != 0;
			lowest = MIN(lowest, segment.paddr);
		}
	}
	return relocatable ? lowest : image->memory;
}

/* One more segment to be loaded: its place, checked against the memory and those before it, and its file. */
static bool
mdt_segment_add(struct darwin_mdt_image *image, const char *root, const char *name, uint32_t number, const struct elf_segment *entry,
    uint64_t base)
{
	struct darwin_mdt_segment *const segment = &image->segment[image->segments];
	struct mdt_piece piece;

	if (!mdt_within(entry, base, image->memory_size)) {
		image->loud("%s: segment %u (%#x, %#x bytes) is not within the %#x bytes from %#llx\n", image->who, number, entry->paddr,
		    entry->memory_size, image->memory_size, base);
		return false;
	}
	piece = (struct mdt_piece){ .at = (uint32_t)(entry->paddr - base), .file_size = entry->file_size, .memory_size = entry->memory_size };
	for (unsigned s = 0; s < image->segments; s++) {
		const struct mdt_piece *const before = &image->segment[s].piece;

		if (!mdt_apart(piece.at, piece.memory_size, before->at, before->memory_size)) {
			image->loud("%s: segment %u (%#x, %#x bytes) is loaded over one before it\n", image->who, number, entry->paddr,
			    entry->memory_size);
			return false;
		}
	}
	*segment = (struct darwin_mdt_segment){ .entry = *entry };
	if (piece.file_size != 0 && !mdt_segment_file(image, root, name, number, piece.file_size, &segment->file)) {
		return false;
	}
	piece.file = segment->file.data;
	segment->piece = piece;
	image->segments++;
	image->size = MAX(image->size, (uint32_t)((piece.at + (uint64_t)piece.memory_size + MDT_FOUR_KB) & ~(uint64_t)MDT_FOUR_KB));
	return true;
}

static bool
mdt_read(struct darwin_mdt_image *image, const char *root, const char *name)
{
	uint64_t base, files = 0;
	uint32_t lowest = UINT32_MAX;
	char path[128];

	snprintf(path, sizeof(path), "%s.mdt", name);
	if (!darwin_firmware_read(&image->header, root, path, PAGE_SIZE)) {
		image->loud("%s: no firmware file %s: it is the phone's own, from its /vendor/firmware_mnt/image or /vendor/firmware\n",
		    image->who, path);
		return false;
	}
	image->entries = mdt_segment_count(image->header.data, image->header.size, MDT_SEGMENTS_MOST, PAGE_SIZE);
	if (image->entries == 0) {
		const uint8_t *const header = image->header.data;

		/* (say which check it failed, where the file itself says) */
		image->loud("%s: %s is not such a header (%llu bytes, %u segments in its table, 3 to %u taken)\n", image->who, path,
		    image->header.size, image->header.size >= 46 && memcmp(header, "\177ELF", 4) == 0 ? header[44] | header[45] << 8 : 0,
		    MDT_SEGMENTS_MOST);
		return false;
	}
	if (!mdt_hashes(image, root, name)) {
		return false;
	}
	base = mdt_base(image);
	for (uint32_t i = 0; i < image->entries; i++) {
		struct elf_segment entry;

		mdt_segment(image->header.data, i, &entry);
		if (!mdt_loaded(&entry)) {
			continue;
		}
		if (!mdt_segment_add(image, root, name, i, &entry, base)) {
			return false;
		}
		lowest = MIN(lowest, image->segment[image->segments - 1].piece.at);
		files += entry.file_size;
	}
	if (image->segments == 0 || lowest != 0) {
		image->loud("%s: %u segments to load, the lowest %#x after the memory's beginning: not what TrustZone takes\n", image->who,
		    image->segments, lowest);
		return false;
	}
	image->say("%s: %s's image is whole (%s): %u bytes of hashes, %u segments, %llu bytes of files, %#x of the %#x bytes from %#llx%s\n",
	    image->who, image->what, darwin_firmware_from(&image->header), image->hashes_size, image->segments, files, image->size,
	    image->memory_size, image->memory, base == image->memory ? "" : ", moved there");
	return true;
}

bool
darwin_mdt_read(struct darwin_mdt_image *image, const char *root, const char *name)
{
	darwin_mdt_release(image);
	if (image->memory == 0 || image->memory_size == 0) {
		image->loud("%s: the board file does not say where %s's memory is\n", image->who, image->what);
		return false;
	}
	if (!mdt_read(image, root, name)) {
		darwin_mdt_release(image);
		return false;
	}
	return true;
}

/* ---- TrustZone, and the image's memory -------------------------------------------------------------------------------- */

/* One of the calls about this image. True: it is done, and TrustZone has nothing against it. */
static bool
mdt_ask(struct darwin_mdt_image *image, const char *what, uint64_t function, uint64_t arguments, uint64_t second, uint64_t third)
{
	uint64_t answer = ~0ull;
	const int32_t result = image->trustzone(what, function, arguments, image->pas, second, third, &answer);

	if (result != 0 || answer != 0) {
		image->loud("%s: TRUSTZONE DOES NOT AGREE %s (%s, image %u): the call returns %d, its answer is %#llx\n", image->who, what,
		    image->what, image->pas, result, answer);
		return false;
	}
	return true;
}

bool
darwin_mdt_introduce(struct darwin_mdt_image *image)
{
	const uint32_t table_end = MDT_ELF_HEADER + MDT_SEGMENT * image->entries;

	if (image->segments == 0 || image->hashes == NULL) {
		return false;
	}
	mdt_metadata_release(image);
	if (kmem_alloc(kernel_map, &image->metadata, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		image->metadata = 0;
		image->loud("%s: no memory for the header\n", image->who);
		return false;
	}
	/* the ELF header, the table and the hashes, one behind the other; TrustZone reads memory, not this processor's cache */
	memcpy((void *)image->metadata, image->header.data, table_end);
	memcpy((void *)(image->metadata + table_end), image->hashes, image->hashes_size);
	darwin_cache_flush(image->metadata, image->metadata + PAGE_SIZE);
	darwin_barrier();
	if (!mdt_ask(image, "to take the image's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, kvtophys(image->metadata), 0)) {
		mdt_metadata_release(image);
		return false;
	}
	image->introduced = true;
	image->say("%s: TRUSTZONE ACCEPTS THE SIGNATURE OF %s's IMAGE FROM THIS KERNEL\n", image->who, image->what);
	return mdt_ask(image, "where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, image->memory,
	    image->whole_memory ? image->memory_size : image->size);
}

bool
darwin_mdt_place(struct darwin_mdt_image *image)
{
	volatile uint8_t *memory;
	uint64_t written = 0, cleared = 0, wrong = 0;

	image->placed = false;
	if (image->segments == 0) {
		return false;
	}
	/* (mapped for as long as this takes: tens of megabytes do not fit where what stays is mapped) */
	memory = (volatile uint8_t *)ml_io_map_unmappable(image->memory, image->size, VM_WIMG_WCOMB);
	if (memory == NULL) {
		image->loud("%s: %s's memory cannot be mapped (%#x bytes at %#llx)\n", image->who, image->what, image->size, image->memory);
		return false;
	}
	for (unsigned s = 0; s < image->segments; s++) {
		const struct mdt_piece *const piece = &image->segment[s].piece;

		mdt_piece_put(memory, piece);
		written += piece->file_size;
		cleared += piece->memory_size - piece->file_size;
	}
	darwin_barrier();
	for (unsigned s = 0; s < image->segments; s++) {
		const struct mdt_piece *const piece = &image->segment[s].piece;
		const uint64_t differ = mdt_piece_differs(memory, piece);

		if (differ != 0 && wrong == 0) {
			image->loud("%s: the segment at +%#x (%#x bytes, %#x of them its file's) reads back wrong in %llu places\n", image->who,
			    piece->at, piece->memory_size, piece->file_size, differ);
		}
		wrong += differ;
	}
	darwin_barrier();
	darwin_io_unmap((vm_offset_t)memory, image->size);
	image->say("%s: %u segments in their place, %llu bytes written and %llu cleared; read back, %llu words or bytes differ\n", image->who,
	    image->segments, written, cleared, wrong);
	image->placed = wrong == 0;
	return image->placed;
}

bool
darwin_mdt_start(struct darwin_mdt_image *image)
{
	bool started;

	if (!image->introduced || !image->placed) {
		return false;
	}
	image->placed = false;                  /* (whatever the answer: the memory is not ours to look at now) */
	started = mdt_ask(image, "to check the image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, 0, 0);
	mdt_metadata_release(image);
	return started;
}

/* (also of an image that a kernel before this one left running: TrustZone knows it by its number) */
bool
darwin_mdt_stop(struct darwin_mdt_image *image)
{
	image->introduced = false;
	return mdt_ask(image, "to shut it down and forget the image", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, 0, 0);
}

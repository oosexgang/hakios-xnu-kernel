/*
 * A file of firmware, whole, from wherever this phone has it (Linux: request_firmware(), drivers/base/firmware_loader).
 *
 * The phone's firmware is not this project's, and is never in its repository: it is the phone's own. It is looked for in the small image
 * that travels with the kernel (fw/ of it), in what the loader has read from the phone's partitions and left in memory
 * (bsd/dev/board/storage/image.c
 * finds both), and then on the root file system, which is there only once it is mounted: a driver that may begin before waits for it.
 *
 *	struct darwin_firmware file;
 *
 *	if (darwin_firmware_read(&file, "fw", "adsp.mdt", most)) {
 *		... file.data, file.size ...
 *		darwin_firmware_release(&file);
 *	}
 *
 * What is found in memory is lent: it is read where it lies and written by nobody. What is read from the root is memory of the caller's,
 * which darwin_firmware_release() gives back; it knows which of them it has, so nobody else has to.
 */
#ifndef DARWIN_FIRMWARE_H
#define DARWIN_FIRMWARE_H

#include <stdbool.h>
#include <mach/mach_types.h>
#include <sys/types.h>

struct darwin_firmware {
	const uint8_t *data;                    /* NULL: none */
	uint64_t size;
	bool ours;                              /* memory taken for it (kalloc_data()), `size' bytes of it */
};

/*
 * The file NAME: of fw/ in the small image or the loader's, else of the directory ROOT of the root file system ("fw"; NULL: not looked
 * for there). False: there is none, it is empty or larger than `most', or it cannot be read, which is said; *file then holds nothing.
 */
extern bool darwin_firmware_read(struct darwin_firmware *file, const char *root, const char *name, uint64_t most);
/* Given back, if there is anything to be. It then holds nothing, and may be released again. */
extern void darwin_firmware_release(struct darwin_firmware *file);
/* Where it came from, for the log. */
extern const char *darwin_firmware_from(const struct darwin_firmware *file);
/* Whether there is such a file now, without reading it; *size, unless NULL: how large it is. */
extern bool darwin_firmware_exists(const char *root, const char *name, uint64_t *size);

/* ---- bsd/dev/board/storage/image.c: what is in memory ---- */

/*
 * The file NAME of the directory DIR of one of the RAM disks, or, for a directory of firmware ("fw..."), of the loader's pack, where a NAME
 * that ends in '*' is the first that begins so. Never given back. *disk, unless NULL: which RAM disk, -1 for the pack.
 */
extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk);
/* The files of the loader's pack one after the other, from 0 on; NULL after the last. */
extern const uint8_t *darwin_firmware_pack_file(uint32_t index, const char **name, uint64_t *size);
/* The only one whose name begins and ends so; NULL, and *count says how many, where there are none or several that differ. */
extern const uint8_t *darwin_firmware_pack_only(const char *begins, const char *ends, const char **name, uint64_t *size, unsigned *count);

#endif /* DARWIN_FIRMWARE_H */

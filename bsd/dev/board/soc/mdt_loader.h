/*
 * A processor's firmware from its files to its start (Linux: drivers/soc/qcom/mdt_loader.c and its qcom_scm_pas_* calls).
 *
 * The audio DSP, the modem, the Wi-Fi's DSP and the IPA each run a firmware that TrustZone has to have checked: it is given the image's
 * header, with the hashes of its segments and the signature over them, then told where the image will be, and only when the segments lie
 * there does it check them and let the processor go ("peripheral authentication service", PAS). The steps, in their order:
 *
 *	static struct darwin_mdt_image image = { .who = "adsp", .what = "the audio DSP", .say = say, .loud = tell,
 *	    .trustzone = scm, .pas = 1 };
 *
 *	image.memory = ..., image.memory_size = ...;            the memory the board reserves for it
 *	darwin_mdt_read(&image, "fw", "adsp")                   adsp.mdt and its adsp.bNN, found and checked (bsd/dev/board/soc/mdt.h)
 *	darwin_mdt_introduce(&image)                            TrustZone takes the header, and the place
 *	darwin_mdt_place(&image)                                the segments written there, and read back
 *	darwin_mdt_start(&image)                                TrustZone checks them and starts the processor
 *	darwin_mdt_stop(&image)                                 and stops it, clearing its memory
 *
 * Each is false when it is not done, says why, and may not be followed by the next. What has been read is given back by
 * darwin_mdt_release(), which may be called at any time. One caller at a time: the driver's lock, or its one thread.
 */
#ifndef DARWIN_MDT_LOADER_H
#define DARWIN_MDT_LOADER_H

#include <stdbool.h>
#include <mach/mach_types.h>
#include <mach/vm_types.h>
#include <sys/cdefs.h>
#include "firmware.h"
#include "mdt.h"

#define MDT_SEGMENTS_MOST       64      /* the POCO X5 Pro's audio DSP has 38 segments, chenfeng's (sm8635) 54 */

struct darwin_mdt_segment {
	struct elf_segment entry;               /* as the header has it */
	struct mdt_piece piece;                 /* where it goes and what it is */
	struct darwin_firmware file;
};

struct darwin_mdt_image {
	/* the driver's, before anything is asked */
	const char *who;                        /* what a line of the log begins with: "adsp" */
	const char *what;                       /* whose image it is, in words: "the audio DSP" */
	int (*say)(const char *format, ...) __printflike(1, 2);
	int (*loud)(const char *format, ...) __printflike(1, 2);        /* ... and what went wrong, which is read first */
	/* one call to TrustZone (bsd/dev/board/soc/scm.h), said and paced as the driver does: its status, 0 done, and what it answers */
	int32_t (*trustzone)(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
	    uint64_t *answer);
	uint32_t pas;                           /* TrustZone's number of the image (a device tree's qcom,pas-id) */
	bool whole_memory;                      /* TrustZone is told all of the memory is the image's, not what it takes of it */
	uint64_t memory;                        /* the memory reserved for it */
	uint32_t memory_size;

	/* what there is of it */
	struct darwin_firmware header;          /* the .mdt */
	struct darwin_firmware hashes_file;     /* the segment of hashes' own file, where the .mdt lacks them */
	const uint8_t *hashes;
	uint32_t hashes_size;
	uint32_t entries;                       /* of the table of segments */
	struct darwin_mdt_segment segment[MDT_SEGMENTS_MOST];
	unsigned segments;                      /* those that are loaded; 0: nothing has been read */
	uint32_t size;                          /* of the memory, as far as the image goes */
	vm_offset_t metadata;                   /* the page TrustZone was given: its to use until it has started the image */
	bool introduced;                        /* TrustZone has taken the header, and would have to be told to forget it */
	bool placed;                            /* the image is in its memory, as it is in its files */
};

/*
 * The image NAME ("modem", "image/yupik_ipa_fws") from the files NAME.mdt and NAME.bNN (board/firmware.h: ROOT is the root file system's
 * directory, or NULL), and everything its header says checked: nothing of it is out of the memory, or over another part of it. What was
 * read before is given back first.
 */
extern bool darwin_mdt_read(struct darwin_mdt_image *image, const char *root, const char *name);
extern bool darwin_mdt_introduce(struct darwin_mdt_image *image);
extern bool darwin_mdt_place(struct darwin_mdt_image *image);
extern bool darwin_mdt_start(struct darwin_mdt_image *image);
extern bool darwin_mdt_stop(struct darwin_mdt_image *image);
/* The files given back (the image stays in its memory, and may be started), or everything. */
extern void darwin_mdt_release_files(struct darwin_mdt_image *image);
extern void darwin_mdt_release(struct darwin_mdt_image *image);

#endif /* DARWIN_MDT_LOADER_H */

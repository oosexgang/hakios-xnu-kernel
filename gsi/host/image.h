/*
 * Darwin GSI: the kernel's image, a 64-bit Mach-O (image.c).
 */
#ifndef _GSI_HOST_IMAGE_H_
#define _GSI_HOST_IMAGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct kernel_image {
	const uint8_t *file;            /* the file as it is, which stays the caller's */
	size_t size;
	uint64_t entry;                 /* (these are the kernel's addresses) */
	uint64_t hi;                    /* past its last segment */
	uint64_t text_lo, text_hi;      /* __TEXT_EXEC, its code */
	uint64_t gate_lo, gate_hi;      /* __gsi_gate, from which alone it calls Linux */
	uint32_t symbols, nsyms;        /* its symbols, in the file, and their names */
	uint32_t names, names_size;
};

/* what is in the file, which name says the name of, all of it within the file; false, and why is said: it is no kernel of
 * the GSI's, or not all of one */
bool image_read(struct kernel_image *image, const uint8_t *file, size_t size, const char *name);
/* its segments into the memory: memory is where GSI_KERNEL_BASE is seen, with room up to the image's hi */
void image_place(const struct kernel_image *image, uint8_t *memory);
/* symbol i, where it is a function or a variable of the kernel's: its name and address; else NULL */
const char *image_symbol(const struct kernel_image *image, uint32_t i, uint64_t *address);

#endif /* _GSI_HOST_IMAGE_H_ */

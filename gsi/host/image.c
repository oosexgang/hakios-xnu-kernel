/*
 * Darwin GSI: the kernel's image, a 64-bit Mach-O, read and put into the machine's memory (image.h).
 */
#include <string.h>

#include "image.h"
#include "say.h"
#include "gsi_boot.h"

/* Mach-O (mach-o/loader.h, mach-o/nlist.h) */

#define MH_MAGIC_64     0xFEEDFACFu
#define LC_SYMTAB       0x2
#define LC_UNIXTHREAD   0x5
#define LC_SEGMENT_64   0x19

struct mach_header_64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
	uint32_t cmd, cmdsize; char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
struct section_64 {
	char sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct symtab_command { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct nlist_64 { uint32_t n_strx; uint8_t n_type, n_sect; uint16_t n_desc; uint64_t n_value; };

/* whether the n bytes at offset are the file's */
static bool
within(uint64_t offset, uint64_t n, uint64_t size)
{
	return offset <= size && n <= size - offset;
}

/* a segment's place among the kernel's addresses, and what it is; false: it can be none of the GSI's */
static bool
segment(struct kernel_image *image, const struct segment_command_64 *s, const char *name)
{
	const struct section_64 *sec = (const void *)(s + 1);

	if (s->cmdsize < sizeof(*s) || s->nsects > (s->cmdsize - sizeof(*s)) / sizeof(*sec)) {
		say("darwin-launcher: %s: segment %.16s has sections past its load command\n", name, s->segname);
		return false;
	}
	if (s->vmsize == 0) {
		return true;
	}
	if (s->vmaddr < GSI_KERNEL_LINK || !within(s->vmaddr, s->vmsize, GSI_DYNAMIC_END)) {
		say("darwin-launcher: segment %.16s at 0x%llx is outside the static region\n", s->segname, (unsigned long long)s->vmaddr);
		return false;
	}
	if (s->filesize > s->vmsize || !within(s->fileoff, s->filesize, image->size)) {
		say("darwin-launcher: %s ends before its segment %.16s does: not all of it is there\n", name, s->segname);
		return false;
	}
	if (s->vmaddr + s->vmsize > image->hi) {
		image->hi = s->vmaddr + s->vmsize;
	}
	if (!strncmp(s->segname, "__TEXT_EXEC", 16)) {
		image->text_lo = s->vmaddr;
		image->text_hi = s->vmaddr + s->vmsize;
	}
	for (uint32_t k = 0; k < s->nsects; k++) {
		if (!strncmp(sec[k].sectname, "__gsi_gate", 16)) {
			image->gate_lo = sec[k].addr;
			image->gate_hi = sec[k].addr + sec[k].size;
		}
	}
	return true;
}

bool
image_read(struct kernel_image *image, const uint8_t *file, size_t size, const char *name)
{
	const struct mach_header_64 *mh = (const void *)file;
	const uint8_t *lc = file + sizeof(*mh);
	size_t left;

	memset(image, 0, sizeof(*image));
	image->file = file;
	image->size = size;
	if (size < sizeof(*mh) || mh->magic != MH_MAGIC_64) {
		say("darwin-launcher: %s is not a 64-bit Mach-O\n", name);
		return false;
	}
	left = mh->sizeofcmds;
	if (!within(sizeof(*mh), left, size)) {
		say("darwin-launcher: %s ends in its load commands: not all of it is there\n", name);
		return false;
	}
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const void *)lc;

		if (left < sizeof(*c) || c->cmdsize < sizeof(*c) || c->cmdsize > left || c->cmdsize % 8 != 0) {
			say("darwin-launcher: %s: its load command %u is not within them\n", name, i);
			return false;
		}
		if (c->cmd == LC_SEGMENT_64) {
			if (!segment(image, (const void *)lc, name)) {
				return false;
			}
		} else if (c->cmd == LC_UNIXTHREAD && c->cmdsize >= 16 + 33 * 8) {
			/* arm_thread_state64: x0..x28, fp, lr, sp, pc, after cmd, cmdsize, flavor, count */
			memcpy(&image->entry, lc + 16 + 32 * 8, 8);
		} else if (c->cmd == LC_SYMTAB && c->cmdsize >= sizeof(struct symtab_command)) {
			const struct symtab_command *st = (const void *)lc;

			/* (for a fault's report alone: without them the kernel runs as well) */
			if (st->strsize != 0 && within(st->symoff, (uint64_t)st->nsyms * sizeof(struct nlist_64), size) &&
			    within(st->stroff, st->strsize, size) && file[st->stroff + st->strsize - 1] == 0) {
				image->symbols = st->symoff;
				image->nsyms = st->nsyms;
				image->names = st->stroff;
				image->names_size = st->strsize;
			} else {
				say("darwin-launcher: %s: its symbols are not all there: a fault will be told without names\n", name);
			}
		}
		lc += c->cmdsize;
		left -= c->cmdsize;
	}
	if (image->entry == 0 || image->text_lo == 0 || image->gate_lo == 0) {
		say("darwin-launcher: the image has no entry, __TEXT_EXEC or __gsi_gate: not a GSI's kernel\n");
		return false;
	}
	if (image->entry < image->text_lo || image->entry >= image->text_hi || image->gate_lo < image->text_lo ||
	    image->gate_hi > image->text_hi || image->gate_hi < image->gate_lo) {
		say("darwin-launcher: %s: its entry or __gsi_gate is not in its code\n", name);
		return false;
	}
	return true;
}

void
image_place(const struct kernel_image *image, uint8_t *memory)
{
	const struct mach_header_64 *mh = (const void *)image->file;
	const uint8_t *lc = image->file + sizeof(*mh);

	for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
		const struct segment_command_64 *s = (const void *)lc;

		if (s->cmd == LC_SEGMENT_64 && s->vmsize != 0 && s->filesize != 0) {
			memcpy(memory + (s->vmaddr - GSI_KERNEL_BASE), image->file + s->fileoff, s->filesize);
		}
	}
}

const char *
image_symbol(const struct kernel_image *image, uint32_t i, uint64_t *address)
{
	struct nlist_64 nl;             /* (which the file may have at any byte) */

	memcpy(&nl, image->file + image->symbols + (uint64_t)i * sizeof(nl), sizeof(nl));
	if ((nl.n_type & 0xe0) != 0 || (nl.n_type & 0x0e) != 0x0e || nl.n_strx >= image->names_size) {
		return NULL;
	}
	*address = nl.n_value;
	return (const char *)(image->file + image->names + nl.n_strx);
}

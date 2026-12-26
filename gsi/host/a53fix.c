/*
 * Darwin GSI: the kernel's image (kernel.gsi, linked by ld64, which has no --fix-cortex-a53-843419) kept off the
 * Cortex-A53's errata 843419 and 835769, as Android's toolchain keeps darwin-launcher, the stub and gpud (lld's
 * --fix-cortex-a53-843419, clang's -mfix-cortex-a53-835769: the NDK's clang turns both on): the kernel runs on the
 * phone's processors, an A53 among them on the Snapdragon 4xx and 6xx and the 835's silver cores. Run by build.sh on
 * the linked image, whatever phone it is for (a few hundred instructions moved: nothing a processor without the errata
 * would notice).
 *
 * The same code as the kernel's for the shared cache (gsi/kernel/gsi_lse.h): each 843419 ADRP and each 835769
 * multiply-accumulate of the image's code -- its sections of instructions, but __gsi_gate, whose system calls are the
 * kernel's alone -- becomes a branch to a trampoline of it (the ADRP's immediate made from the trampoline's page) and
 * a branch back, in the section the link left for them, zeros (__TEXT_EXEC,__a53fix). The sites are found in the
 * image as linked, before any is changed: a section's whole code is seen, no page's end.
 *
 *   a53fix kernel.gsi           in place; exit 1 if the section is missing or too small, 0 if done (or done before)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/gsi_lse.h"

#define MH_MAGIC_64             0xfeedfacfu
#define LC_SEGMENT_64           0x19u
#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u

struct sect {
	char            seg[17], name[17];
	uint64_t        addr, size;
	uint32_t        off, flags;
};

static uint8_t *image;
static size_t image_len;

static uint32_t rd32(size_t at) { uint32_t v; memcpy(&v, image + at, 4); return v; }
static uint64_t rd64(size_t at) { uint64_t v; memcpy(&v, image + at, 8); return v; }

int
main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: a53fix kernel.gsi\n");
		return 2;
	}
	FILE *f = fopen(argv[1], "rb");
	if (f == NULL || fseek(f, 0, SEEK_END) != 0) {
		perror(argv[1]);
		return 1;
	}
	image_len = (size_t)ftell(f);
	rewind(f);
	image = malloc(image_len);
	if (image == NULL || fread(image, 1, image_len, f) != image_len) {
		perror(argv[1]);
		return 1;
	}
	fclose(f);
	if (image_len < 32 || rd32(0) != MH_MAGIC_64) {
		fprintf(stderr, "a53fix: %s: not a 64-bit Mach-O\n", argv[1]);
		return 1;
	}

	/* the sections: those of instructions, and the trampolines' */
	struct sect secs[64], fix = { .size = 0 };
	unsigned nsecs = 0;
	const uint32_t ncmds = rd32(16);
	size_t lc = 32;
	for (uint32_t c = 0; c < ncmds && lc + 8 <= image_len; c++) {
		const uint32_t cmd = rd32(lc), cmdsize = rd32(lc + 4);
		if (cmd == LC_SEGMENT_64) {
			const uint32_t ns = rd32(lc + 64);
			for (uint32_t q = 0; q < ns; q++) {
				const size_t so = lc + 72 + 80 * (size_t)q;
				struct sect s;
				memset(&s, 0, sizeof(s));
				memcpy(s.name, image + so, 16);
				memcpy(s.seg, image + so + 16, 16);
				s.addr = rd64(so + 32);
				s.size = rd64(so + 40);
				s.off = rd32(so + 48);
				s.flags = rd32(so + 64);
				if (strcmp(s.seg, "__TEXT_EXEC") == 0 && strcmp(s.name, "__a53fix") == 0) {
					fix = s;
				} else if ((s.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0 &&
				    strcmp(s.name, "__gsi_gate") != 0 && nsecs < 64) {
					secs[nsecs++] = s;
				}
			}
		}
		lc += cmdsize;
	}
	if (fix.size == 0 || (uint64_t)fix.off + fix.size > image_len) {
		fprintf(stderr, "a53fix: %s: no section __TEXT_EXEC,__a53fix for the trampolines\n", argv[1]);
		return 1;
	}
	for (uint64_t i = 0; i < fix.size; i++) {
		if (image[fix.off + i] != 0) {
			printf("a53fix: %s: done before\n", argv[1]);
			return 0;
		}
	}

	/* the sites, of the image as linked; then each moved */
	uint64_t used = 0;
	unsigned adrps = 0, macs = 0;
	for (unsigned s = 0; s < nsecs; s++) {
		const uint64_t n = secs[s].size / 4;
		if ((uint64_t)secs[s].off + secs[s].size > image_len || n == 0) {
			continue;
		}
		uint32_t *w = malloc(n * 4);
		uint8_t *site = calloc(n, 1);
		if (w == NULL || site == NULL) {
			return 1;
		}
		memcpy(w, image + secs[s].off, n * 4);
		for (uint64_t i = 0; i < n; i++) {
			site[i] = gsi_lse_a53_site(w, (unsigned)i, (unsigned)n, secs[s].addr + 4 * i);
		}
		for (uint64_t i = 0; i < n; i++) {
			if (!site[i]) {
				continue;
			}
			const uint64_t at = secs[s].addr + 4 * i, to = fix.addr + used;
			uint32_t t[GSI_LSE_WORDS];
			const unsigned k = gsi_lse_moved(w[i], at, to, t);
			if (k == 0 || used + 4 * k > fix.size) {
				fprintf(stderr, "a53fix: %s: %s at %#llx: %s\n", argv[1], k == 0 ? "no trampoline" : "no room",
				    (unsigned long long)at, k == 0 ? "out of reach" : "__a53fix is too small");
				return 1;
			}
			memcpy(image + fix.off + used, t, 4 * k);
			const uint32_t b = gsi_lse_b(at, to);
			memcpy(image + secs[s].off + 4 * i, &b, 4);
			used += 4 * k;
			if (gsi_lse_is_adrp(w[i])) {
				adrps++;
			} else {
				macs++;
			}
		}
		free(w);
		free(site);
	}

	f = fopen(argv[1], "r+b");
	if (f == NULL || fwrite(image, 1, image_len, f) != image_len || fclose(f) != 0) {
		perror(argv[1]);
		return 1;
	}
	printf("a53fix: %s: %u ADRP (843419) and %u multiply-accumulates (835769) moved, %llu of %llu bytes\n", argv[1],
	    adrps, macs, (unsigned long long)used, (unsigned long long)fix.size);
	return 0;
}

/*
 * The kernel's way round the Cortex-A53's errata 843419 and 835769 in the shared cache's code (gsi/kernel/gsi_lse.h:
 * gsi_lse_a53_site(), gsi_lse_moved()). Built for aarch64 and run under qemu-aarch64 (-cpu cortex-a53 and max).
 *
 * Which words of a page are taken, on pages made here word by word, each case labelled by hand from the errata's
 * descriptions (ARM's notices; lld's AArch64ErrataFix.cpp and GCC's -mfix-cortex-a53-835769 make the same code): an
 * ADRP at 0xff8 or 0xffc of a 4 KB block, a load or store after it that does not load its register, and a load or store
 * of an unsigned immediate offset from it third or fourth (not after a branch); a 64-bit multiply-accumulate right
 * after a load or store; at a page's ends, what the page cannot see taken as the worst.
 *
 * What a moved instruction does: the trampoline's ADRP (its immediate made from the trampoline's page) against the
 * ADRP run at the site, with the trampoline near, a page away, and 100 MB above and below; a multiply-accumulate
 * against itself run in place, every kind, registers random -- every register after it as the instruction leaves them.
 *
 *   gsi_a53_test SCENARIO           one scenario a process
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../gsi/kernel/gsi_lse.h"

static int failures;
#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			if (failures++ < 20) {                                                                         \
				printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                               \
				printf(__VA_ARGS__);                                                                   \
				printf("\n");                                                                          \
			}                                                                                              \
		}                                                                                                      \
	} while (0)

/* ---- the instructions -------------------------------------------------------------------------------------------- */

static uint32_t adrp(unsigned d, int32_t pages)
{ const uint32_t u = (uint32_t)pages & 0x1fffffu; return 0x90000000u | (u & 3) << 29 | (u >> 2) << 5 | d; }
static uint32_t ldr_x(unsigned t, unsigned n, unsigned off) { return 0xf9400000u | (off / 8) << 10 | n << 5 | t; }
static uint32_t str_x(unsigned t, unsigned n, unsigned off) { return 0xf9000000u | (off / 8) << 10 | n << 5 | t; }
static uint32_t ldr_w(unsigned t, unsigned n, unsigned off) { return 0xb9400000u | (off / 4) << 10 | n << 5 | t; }
static uint32_t str_w(unsigned t, unsigned n, unsigned off) { return 0xb9000000u | (off / 4) << 10 | n << 5 | t; }
static uint32_t ldr_reg(unsigned t, unsigned n, unsigned m) { return 0xf8606800u | m << 16 | n << 5 | t; }
static uint32_t ldr_post(unsigned t, unsigned n) { return 0xf8408400u | n << 5 | t; }       /* ldr xt, [xn], #8 */
static uint32_t stp_x(unsigned a, unsigned b, unsigned n) { return 0xa9000000u | b << 10 | n << 5 | a; }
static uint32_t ldp_x(unsigned a, unsigned b, unsigned n) { return 0xa9400000u | b << 10 | n << 5 | a; }
static uint32_t ldr_q(unsigned t, unsigned n, unsigned off) { return 0x3dc00000u | (off / 16) << 10 | n << 5 | t; }
static uint32_t add_x(unsigned d, unsigned n, unsigned imm) { return 0x91000000u | imm << 10 | n << 5 | d; }
static uint32_t madd_x(unsigned d, unsigned n, unsigned m, unsigned a) { return 0x9b000000u | m << 16 | a << 10 | n << 5 | d; }
static uint32_t madd_w(unsigned d, unsigned n, unsigned m, unsigned a) { return 0x1b000000u | m << 16 | a << 10 | n << 5 | d; }
#define NOP     0xd503201fu
#define B_FWD   0x14000004u
#define CBZ     0xb4000080u
#define RET     0xd65f03c0u

/* ---- which words are taken --------------------------------------------------------------------------------------- */

#define WORDS   4096                    /* a page of 16 KB */
static uint32_t page[WORDS];
static const uint64_t VA = 0x180000000ull;      /* (the page's address: its low bits are what count) */

static void
page_clear(void)
{
	for (unsigned i = 0; i < WORDS; i++) {
		page[i] = NOP;
	}
}

/* the words taken, as a list, against the ones expected */
static void
expect(const char *what, const unsigned *want, unsigned nwant, unsigned words)
{
	unsigned got[64], ngot = 0;

	for (unsigned i = 0; i < words; i++) {
		if (gsi_lse_a53_site(page, i, words, VA + 4 * (uint64_t)i) && ngot < 64) {
			got[ngot++] = i;
		}
	}
	int same = ngot == nwant;
	for (unsigned k = 0; same && k < ngot; k++) {
		same = got[k] == want[k];
	}
	if (!same) {
		char g[256] = "", w[256] = "";
		for (unsigned k = 0; k < ngot && k < 16; k++) {
			snprintf(g + strlen(g), sizeof(g) - strlen(g), " %#x", got[k] * 4);
		}
		for (unsigned k = 0; k < nwant && k < 16; k++) {
			snprintf(w + strlen(w), sizeof(w) - strlen(w), " %#x", want[k] * 4);
		}
		CHECK(0, "%s: taken at%s, not at%s", what, ngot ? g : " none", nwant ? w : " none");
	}
}

#define AT(off) ((off) / 4)

/* 843419's sequences, in a page and not */
static void
scenario_843419(void)
{
	struct { const char *what; unsigned at; uint32_t seq[4]; int taken; } c[] = {
		/* the errata notice's: ADRP; a store; the load of an offset from it */
		{ "adrp 0xff8, str, ldr [rn]", 0xff8, { adrp(8, 3), str_x(1, 2, 8), ldr_x(0, 8, 16), RET }, 1 },
		{ "adrp 0xffc, str, ldr [rn]", 0xffc, { adrp(8, 3), str_x(1, 2, 8), ldr_x(0, 8, 16), RET }, 1 },
		/* the fourth instruction: one between that is not a branch */
		{ "adrp, ldr, add, str [rn]", 0x1ff8, { adrp(8, -2), ldr_w(9, 8, 0x910), add_x(9, 9, 1), str_w(9, 8, 0x910) }, 1 },
		{ "adrp, stp, add, ldr [rn]", 0x2ffc, { adrp(3, 1), stp_x(4, 5, 6), add_x(7, 7, 1), ldr_x(0, 3, 0) }, 1 },
		{ "adrp, ldr q, ldr [rn]", 0xff8, { adrp(5, 9), ldr_q(1, 2, 32), ldr_x(0, 5, 8), RET }, 1 },
		{ "adrp, ldr [x,x], ldr [rn]", 0x1ffc, { adrp(5, 9), ldr_reg(1, 2, 3), str_x(0, 5, 8), RET }, 1 },
		/* (any access second is taken: lld's list is narrower -- no LDP, no load-exclusive -- the worst assumed here) */
		{ "adrp, ldp, ldr [rn]", 0xff8, { adrp(5, 9), ldp_x(1, 2, 3), ldr_x(0, 5, 8), RET }, 1 },
		/* not: the ADRP elsewhere in its 4 KB */
		{ "adrp at 0xff4", 0xff4, { adrp(8, 3), str_x(1, 2, 8), ldr_x(0, 8, 16), RET }, 0 },
		{ "adrp at 0x1000", 0x1000, { adrp(8, 3), str_x(1, 2, 8), ldr_x(0, 8, 16), RET }, 0 },
		/* not: the second not a load or store */
		{ "adrp, add, ldr [rn]", 0xff8, { adrp(8, 3), add_x(1, 2, 8), ldr_x(0, 8, 16), RET }, 0 },
		/* not: the second loads the ADRP's register (what follows is from that) */
		{ "adrp, ldr rn,[x], ldr [rn]", 0xff8, { adrp(8, 3), ldr_x(8, 2, 8), ldr_x(0, 8, 16), RET }, 0 },
		/* not: a branch third */
		{ "adrp, str, b, ldr [rn]", 0xff8, { adrp(8, 3), str_x(1, 2, 8), B_FWD, ldr_x(0, 8, 16) }, 0 },
		{ "adrp, str, cbz, ldr [rn]", 0xffc, { adrp(8, 3), str_x(1, 2, 8), CBZ, ldr_x(0, 8, 16) }, 0 },
		/* not: the last from another register, or not of an unsigned immediate */
		{ "adrp, str, ldr [other]", 0xff8, { adrp(8, 3), str_x(1, 2, 8), ldr_x(0, 9, 16), RET }, 0 },
		{ "adrp, str, add, ldr [other]", 0xff8, { adrp(8, 3), str_x(1, 2, 8), add_x(1, 1, 1), ldr_x(0, 9, 16) }, 0 },
		{ "adrp, str, ldr [rn], #8", 0xff8, { adrp(8, 3), str_x(1, 2, 8), ldr_post(0, 8), RET }, 0 },
		{ "adrp, str, nop, nop", 0xff8, { adrp(8, 3), str_x(1, 2, 8), NOP, NOP }, 0 },
	};
	for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
		page_clear();
		for (unsigned j = 0; j < 4; j++) {
			page[AT(c[k].at) + j] = c[k].seq[j];
		}
		const unsigned want = AT(c[k].at);
		expect(c[k].what, &want, c[k].taken ? 1 : 0, WORDS);
	}
}

/* at a page's end: what follows is in the next page, which the fill cannot see -- taken unless what it sees says not */
static void
scenario_page_end(void)
{
	unsigned want;

	page_clear();
	page[AT(0x3ffc)] = adrp(8, 3);                          /* (its second in the next page) */
	want = AT(0x3ffc);
	expect("adrp at the page's last word", &want, 1, WORDS);

	page_clear();
	page[AT(0x3ff8)] = adrp(8, 3);
	page[AT(0x3ffc)] = str_x(1, 2, 8);                      /* (the third and fourth in the next page) */
	want = AT(0x3ff8);
	expect("adrp, str at the page's end", &want, 1, WORDS);

	page_clear();
	page[AT(0x3ff8)] = adrp(8, 3);
	page[AT(0x3ffc)] = add_x(1, 2, 8);                      /* (no access second: no sequence, whatever follows) */
	expect("adrp, add at the page's end", NULL, 0, WORDS);

	/* a page of 4 KB (a process's of 4 KB pages): every 0xff8 and 0xffc is its end */
	page_clear();
	page[AT(0xffc)] = adrp(8, 3);
	want = AT(0xffc);
	expect("adrp at a 4 KB page's last word", &want, 1, 1024);

	/* 835769's: a multiply-accumulate first, its access in the previous page */
	page_clear();
	page[0] = madd_x(0, 1, 2, 3);
	want = 0;
	expect("madd at the page's first word", &want, 1, WORDS);
}

/* 835769's multiply-accumulates */
static void
scenario_835769(void)
{
	static const uint32_t macs[] = {
		0x9b030c20u,    /* madd x0, x1, x3, x3 */
		0x9b038c20u,    /* msub x0, x1, x3, x3 */
		0x9b230c20u,    /* smaddl x0, w1, w3, x3 */
		0x9b238c20u,    /* smsubl x0, w1, w3, x3 */
		0x9ba30c20u,    /* umaddl x0, w1, w3, x3 */
		0x9ba38c20u,    /* umsubl x0, w1, w3, x3 */
	};
	static const uint32_t not_macs[] = {
		0x9b037c20u,    /* mul x0, x1, x3 (madd's addend xzr) */
		0x9b23fc20u,    /* smnegl (smsubl's addend xzr) */
		0x9b437c20u,    /* smulh x0, x1, x3 */
		0x1b030c20u,    /* madd w0, w1, w3, w3 (32 bits) */
		0x9b030c20u ^ 0x00200000u ^ 0x00400000u,        /* (op31 011: unallocated) */
	};
	static const uint32_t accesses[] = { 0xf9400441u /* ldr x1, [x2, #8] */, 0xb9000441u /* str w1, [x2, #4] */,
		0xa9400441u /* ldp */, 0xf9800040u /* prfm pldl1keep, [x2] */, 0x3dc00441u /* ldr q1 */, 0xf8408441u };
	for (unsigned m = 0; m < sizeof(macs) / sizeof(macs[0]); m++) {
		for (unsigned a = 0; a < sizeof(accesses) / sizeof(accesses[0]); a++) {
			page_clear();
			page[99] = accesses[a];
			page[100] = macs[m];
			const unsigned want = 100;
			char what[64];
			snprintf(what, sizeof(what), "%08x after %08x", macs[m], accesses[a]);
			expect(what, &want, 1, WORDS);
		}
		/* not after an ALU instruction, a branch, or a NOP */
		const uint32_t before[] = { add_x(1, 1, 1), B_FWD, NOP, madd_x(4, 5, 6, 7) };
		for (unsigned b = 0; b < sizeof(before) / sizeof(before[0]); b++) {
			page_clear();
			page[99] = before[b];
			page[100] = macs[m];
			char what[64];
			snprintf(what, sizeof(what), "%08x after %08x", macs[m], before[b]);
			/* (a multiply-accumulate before: taken itself only if an access is before it -- here a NOP) */
			expect(what, NULL, 0, WORDS);
		}
	}
	for (unsigned m = 0; m < sizeof(not_macs) / sizeof(not_macs[0]); m++) {
		page_clear();
		page[99] = ldr_x(1, 2, 8);
		page[100] = not_macs[m];
		char what[64];
		snprintf(what, sizeof(what), "%08x after a load", not_macs[m]);
		expect(what, NULL, 0, WORDS);
	}
	(void)madd_w;
}

/* ---- what a moved instruction does ------------------------------------------------------------------------------- */

static void
on_ill(int sig)
{
	(void)sig;
	static const char msg[] = "  FAIL: SIGILL\n";
	(void)!write(1, msg, sizeof(msg) - 1);
	_exit(1);
}

/*
 * A function at f: x0 to x7 from the array at x0's address, the instruction (or the branch to its trampoline), the
 * eight back; x0 the array's address, kept in x16 meanwhile (no instruction here uses x16).
 */
static uint32_t *
make_fn(uint32_t *f, uint32_t insn)
{
	unsigned n = 0;

	f[n++] = 0xaa0003f0u;                                   /* mov x16, x0 */
	for (unsigned r = 0; r < 8; r += 2) {
		f[n++] = 0xa9400000u | r << 15 | (r + 1) << 10 | 16u << 5 | r;   /* ldp xr, xr+1, [x16, #8r] */
	}
	f[n++] = insn;
	for (unsigned r = 0; r < 8; r += 2) {
		f[n++] = 0xa9000000u | r << 15 | (r + 1) << 10 | 16u << 5 | r;   /* stp */
	}
	f[n++] = RET;
	return &f[1 + 4];                                       /* the instruction's word */
}

static void
call(uint32_t *f, uint64_t *x)
{
	register uint64_t x0 __asm__("x0") = (uint64_t)x;

	__asm__ volatile ("blr %1" : "+r"(x0) : "r"(f) : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x16", "x30", "memory",
	    "cc");
}

static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint64_t
next(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

/* the region: the function's page in the middle, the trampolines' places around it */
#define REGION  (256ull << 20)
static uint8_t *region;

static void
make_region(void)
{
	region = mmap(NULL, REGION, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (region == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
}

/* insn at the function's place, run itself and by its trampoline at `delta` bytes from it: the same registers after */
static void
one(uint32_t insn, uint64_t fn_off, int64_t delta)
{
	uint32_t *f = (uint32_t *)(region + fn_off);
	uint32_t *site = make_fn(f, insn);
	uint64_t x0[8], a[8], b[8];

	for (unsigned r = 0; r < 8; r++) {
		x0[r] = next();
	}
	__builtin___clear_cache((char *)f, (char *)(f + 64));
	memcpy(a, x0, sizeof(a));
	call(f, a);

	uint32_t *tramp = (uint32_t *)((uint8_t *)site + delta);
	uint32_t w[GSI_LSE_WORDS];
	const unsigned n = gsi_lse_moved(insn, (uint64_t)site, (uint64_t)tramp, w);
	CHECK(n == 2, "%08x: a trampoline of %u words, not 2", insn, n);
	if (n == 0) {
		return;
	}
	memcpy(tramp, w, 4 * n);
	*site = gsi_lse_b((uint64_t)site, (uint64_t)tramp);
	__builtin___clear_cache((char *)f, (char *)(f + 64));
	__builtin___clear_cache((char *)tramp, (char *)(tramp + n));
	memcpy(b, x0, sizeof(b));
	call(f, b);
	for (unsigned r = 0; r < 8; r++) {
		CHECK(a[r] == b[r], "%08x at %#llx, its trampoline %+lld bytes away: x%u %016llx, not %016llx", insn,
		    (unsigned long long)fn_off, (long long)delta, r, (unsigned long long)b[r], (unsigned long long)a[r]);
	}
	memset(tramp, 0, 4 * n);
}

static void
scenario_adrp(void)
{
	/* the function's place: the ADRP at 0xff8 or 0xffc of a 4 KB block, or anywhere */
	static const uint64_t fn_offs[] = { (128ull << 20) + 0xff8 - 20, (128ull << 20) + 0xffc - 20,
		(128ull << 20) + 0x2340 - 20, (128ull << 20) + 0x3ff8 - 20 };
	static const int64_t deltas[] = { 64, 4096, -4096, 12340, -(100ll << 20), 100ll << 20, (100ll << 20) + 0xff8 };
	static const int32_t pages[] = { 0, 1, -1, 3, 0x7ffff, -0x80000, 12345, -54321 };

	for (unsigned f = 0; f < sizeof(fn_offs) / sizeof(fn_offs[0]); f++) {
		for (unsigned d = 0; d < sizeof(deltas) / sizeof(deltas[0]); d++) {
			for (unsigned p = 0; p < sizeof(pages) / sizeof(pages[0]); p++) {
				for (unsigned r = 0; r < 8; r++) {
					one(adrp(r, pages[p]), fn_offs[f], deltas[d] & ~3ll);
				}
			}
		}
	}
	/* (out of reach: a trampoline 4 GB away is refused) */
	uint32_t w[GSI_LSE_WORDS];
	CHECK(gsi_lse_moved(adrp(1, 0x7ffff), 0x100000000ull, 0x100000000ull + (1ull << 33), w) == 0,
	    "an ADRP whose page the trampoline cannot name is refused");
}

static void
scenario_mac(void)
{
	static const uint32_t ops[] = { 0x9b000000u, 0x9b008000u, 0x9b200000u, 0x9b208000u, 0x9ba00000u, 0x9ba08000u };

	for (unsigned i = 0; i < 6000; i++) {
		const unsigned d = (unsigned)(next() % 8), n = (unsigned)(next() % 8), m = (unsigned)(next() % 8);
		const unsigned a = (unsigned)(next() % 8);
		const uint32_t insn = ops[i % 6] | m << 16 | a << 10 | n << 5 | d;
		const int64_t delta = (int64_t)(next() % (200ull << 20)) - (100ll << 20);
		one(insn, (128ull << 20) + ((next() % 4096) & ~3ull), delta & ~3ll);
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "843419", scenario_843419 },
	{ "page_end", scenario_page_end },
	{ "835769", scenario_835769 },
	{ "adrp", scenario_adrp },
	{ "mac", scenario_mac },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	signal(SIGILL, on_ill);
	make_region();
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s\n", failures ? "FAIL" : "ok  ", argv[1]);
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}

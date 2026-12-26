/*
 * The kernel's CBZ in Objective-C's cache hits, on processors without LSE2 (gsi/kernel/gsi_lse.h:
 * gsi_lse_objc_site()). Built for aarch64 and run under qemu-aarch64.
 *
 * sites: which words are taken, and what they become. The sequences are made word by word from the ARM ARM's
 * encodings; the ones of the cache are laid out as its libobjcMsgSend.dylib has them (objc_msgSend at 0x188000848,
 * objc_msgLookup at 0x188000968, objc_msgSendSuper2 at 0x188000b00 of iOS 27.2's cache), and the CBZ each must become is
 * worked out by hand from where its miss goes in that cache -- __objc_msgSend_uncached at 0x188000ca0,
 * __objc_msgLookup_uncached at 0x188000d40, as ipsw names them -- not from the code under test. Left: the same code
 * not stripped of PAC (its BRAB and AUTIB use x10), cache_getImp's hit (which tests its IMP itself), and what only
 * looks like one.
 *
 * run: the hit and its miss as code, run on a bucket of each kind -- right ({IMP, SEL}), torn ({0, SEL}: the SEL seen,
 * its IMP not yet), the other half torn ({IMP, 0}), another selector's -- as the cache has it and as the kernel makes
 * it. As the cache has it, a torn bucket branches to 0 (objc_msgSend) or gives 0 as the IMP (objc_msgLookup, whose
 * caller branches to it); made so, it is a miss; the others the same either way.
 *
 *   gsi_objc_test SCENARIO           one scenario a process
 *   gsi_objc_test torn W R MB        (on a phone, not a scenario) one thread on processor W filling MB of zeroed buckets,
 *                                    each with one STP, one on R reading each with one LDP as it is filled: how often the
 *                                    SEL is seen with the IMP still 0
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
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

/* ---- the instructions (ARM ARM) ---------------------------------------------------------------------------------- */

static uint32_t ldp_post(unsigned t, unsigned t2, unsigned n, int imm)
{ return 0xa8c00000u | ((uint32_t)(imm / 8) & 0x7fu) << 15 | t2 << 10 | n << 5 | t; }
static uint32_t cmp_x(unsigned n, unsigned m) { return 0xeb00001fu | m << 16 | n << 5; }       /* subs xzr, xn, xm */
static uint32_t b_cond(int words, unsigned cond) { return 0x54000000u | ((uint32_t)words & 0x7ffffu) << 5 | cond; }
static uint32_t cbz_x(unsigned t, int words) { return 0xb4000000u | ((uint32_t)words & 0x7ffffu) << 5 | t; }
static uint32_t eor_x(unsigned d, unsigned n, unsigned m, unsigned lsl)
{ return 0xca000000u | m << 16 | lsl << 10 | n << 5 | d; }
static uint32_t br_x(unsigned n) { return 0xd61f0000u | n << 5; }
static uint32_t brab_x(unsigned n, unsigned m) { return 0xd71f0c00u | n << 5 | m; }
static uint32_t autib_x(unsigned d, unsigned n) { return 0xdac11400u | n << 5 | d; }
static uint32_t tbz_x(unsigned t, unsigned bit, int words)
{ return 0x36000000u | (bit >> 5) << 31 | (bit & 31) << 19 | ((uint32_t)words & 0x3fffu) << 5 | t; }
static uint32_t movz_x(unsigned d, unsigned imm) { return 0xd2800000u | imm << 5 | d; }
static uint32_t mov_x(unsigned d, unsigned m) { return 0xaa0003e0u | m << 16 | d; }
#define NOP     0xd503201fu
#define RET     0xd65f03c0u
#define BRK     0xd4388e20u     /* brk #0xc471 */
#define NE      1u
#define EQ      0u

/* ---- the cache's sequences --------------------------------------------------------------------------------------- */

/*
 * objc_msgSend's (NORMAL) hit at `at` of a page of `n` words (as pacstrip leaves it, or with its BRAB): MISS three after
 * it, its CBZ x9 to UNCACHED `uncached` words from MISS
 */
static void normal(uint32_t *w, unsigned at, int uncached, bool stripped)
{
	w[at - 3] = ldp_post(17, 9, 13, -16);
	w[at - 2] = cmp_x(9, 1);
	w[at - 1] = b_cond(4, NE);
	w[at] = eor_x(10, 10, 1, 0);
	w[at + 1] = eor_x(10, 10, 16, 0);
	w[at + 2] = stripped ? br_x(17) : brab_x(17, 10);
	w[at + 3] = cbz_x(9, uncached);
}

/* objc_msgLookup's (LOOKUP): MISS ten after it */
static void lookup(uint32_t *w, unsigned at, int uncached, bool stripped)
{
	w[at - 3] = ldp_post(17, 9, 13, -16);
	w[at - 2] = cmp_x(9, 1);
	w[at - 1] = b_cond(11, NE);
	w[at] = eor_x(10, 10, 1, 0);
	w[at + 1] = eor_x(10, 10, 16, 0);
	w[at + 2] = stripped ? NOP : autib_x(17, 10);
	w[at + 3] = eor_x(10, 17, 17, 1);
	w[at + 4] = tbz_x(10, 62, 2);
	w[at + 5] = BRK;
	w[at + 6] = NOP;                                        /* (paciza x17, stripped) */
	w[at + 7] = cmp_x(16, 15);
	w[at + 8] = NOP;                                        /* (cinc) */
	w[at + 9] = RET;
	w[at + 10] = cbz_x(9, uncached);
}

#define PAGE_WORDS      4096u           /* a page of 16 KB */

static void
sites(void)
{
	static uint32_t w[PAGE_WORDS];

	/* (the words are the cache's: ldp a8ff25b1, cmp eb01013f, b.ne 54000081 / 54000161, eor ca01014a ca10014a) */
	CHECK(ldp_post(17, 9, 13, -16) == 0xa8ff25b1u && cmp_x(9, 1) == 0xeb01013fu && b_cond(4, NE) == 0x54000081u &&
	    b_cond(11, NE) == 0x54000161u && eor_x(10, 10, 1, 0) == 0xca01014au && eor_x(10, 10, 16, 0) == 0xca10014au &&
	    eor_x(10, 17, 17, 1) == 0xca11062au && tbz_x(10, 62, 2) == 0xb6f0004au && brab_x(17, 10) == 0xd71f0e2au &&
	    autib_x(17, 10) == 0xdac11551u, "the encodings");

	/* objc_msgSend at 0x848 of its page: MISS at 0x854, CBZ x9 +0x113 words (0x188000ca0); from 0x848 that is 0x116 */
	memset(w, 0, sizeof(w));
	normal(w, 0x848 / 4, 0x113, true);
	CHECK(w[0x854 / 4] == 0xb4002269u, "objc_msgSend's MISS is the cache's word: %08x", w[0x854 / 4]);
	CHECK(gsi_lse_objc_site(w, 0x848 / 4, PAGE_WORDS) == cbz_x(17, 0x116), "objc_msgSend: %08x",
	    gsi_lse_objc_site(w, 0x848 / 4, PAGE_WORDS));
	CHECK(0x848 + 4 * 0x116 == 0xca0, "objc_msgSend's UNCACHED");

	/* objc_msgSendSuper2 at 0xb00: CBZ x9 at 0xb0c, +0x65 (0x188000ca0); from 0xb00, 0x68 */
	memset(w, 0, sizeof(w));
	normal(w, 0xb00 / 4, 0x65, true);
	CHECK(w[0xb0c / 4] == 0xb4000ca9u, "objc_msgSendSuper2's MISS: %08x", w[0xb0c / 4]);
	CHECK(gsi_lse_objc_site(w, 0xb00 / 4, PAGE_WORDS) == cbz_x(17, 0x68), "objc_msgSendSuper2: %08x",
	    gsi_lse_objc_site(w, 0xb00 / 4, PAGE_WORDS));
	CHECK(0xb00 + 4 * 0x68 == 0xca0, "objc_msgSendSuper2's UNCACHED");

	/* objc_msgLookup at 0x968: CBZ x9 at 0x990, +0xec (0x188000d40); from 0x968, 0xf6 */
	memset(w, 0, sizeof(w));
	lookup(w, 0x968 / 4, 0xec, true);
	CHECK(w[0x990 / 4] == 0xb4001d89u, "objc_msgLookup's MISS: %08x", w[0x990 / 4]);
	CHECK(gsi_lse_objc_site(w, 0x968 / 4, PAGE_WORDS) == cbz_x(17, 0xf6), "objc_msgLookup: %08x",
	    gsi_lse_objc_site(w, 0x968 / 4, PAGE_WORDS));
	CHECK(0x968 + 4 * 0xf6 == 0xd40, "objc_msgLookup's UNCACHED");
	/* (none of the sequence's other words is taken) */
	for (unsigned i = 0x968 / 4 - 3; i <= 0x990 / 4; i++) {
		CHECK(i == 0x968 / 4 || gsi_lse_objc_site(w, i, PAGE_WORDS) == 0, "word %u taken", i);
	}

	/* UNCACHED before the hit: the CBZ's offset negative, sign and all */
	memset(w, 0, sizeof(w));
	normal(w, 0x800, -0x700, true);
	CHECK(gsi_lse_objc_site(w, 0x800, PAGE_WORDS) == cbz_x(17, 3 - 0x700), "UNCACHED below: %08x",
	    gsi_lse_objc_site(w, 0x800, PAGE_WORDS));
	/* the farthest the CBZ reaches (2^18 words less one, from the hit), and one more: UNCACHED as far as MISS's CBZ
	 * reaches is beyond the hit's by MISS's distance (3 words); below, the hit's CBZ reaches farther than MISS's */
	memset(w, 0, sizeof(w));
	normal(w, 0x100, (1 << 18) - 1 - 3, true);
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == cbz_x(17, (1 << 18) - 1), "the reach: %08x",
	    gsi_lse_objc_site(w, 0x100, PAGE_WORDS));
	normal(w, 0x200, (1 << 18) - 1 - 2, true);
	CHECK(gsi_lse_objc_site(w, 0x200, PAGE_WORDS) == 0, "beyond the reach taken: %08x",
	    gsi_lse_objc_site(w, 0x200, PAGE_WORDS));
	normal(w, 0x300, -(1 << 18), true);
	CHECK(gsi_lse_objc_site(w, 0x300, PAGE_WORDS) == cbz_x(17, 3 - (1 << 18)), "MISS's farthest below: %08x",
	    gsi_lse_objc_site(w, 0x300, PAGE_WORDS));

	/* left: not stripped of PAC, where x10 is the IMP's modifier */
	memset(w, 0, sizeof(w));
	normal(w, 0x100, 0x113, false);
	lookup(w, 0x300, 0xec, false);
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "objc_msgSend with its BRAB taken");
	CHECK(gsi_lse_objc_site(w, 0x300, PAGE_WORDS) == 0, "objc_msgLookup with its AUTIB taken");

	/* left: cache_getImp's hit (b.ne; mov x0, x17; cbz x0, ...; eor; eor; autib x0, x10 ...) -- 0x188000e18 */
	memset(w, 0, sizeof(w));
	w[0x100 - 3] = b_cond(11, NE);
	w[0x100 - 2] = mov_x(0, 17);
	w[0x100 - 1] = cbz_x(0, 8);
	w[0x100] = eor_x(10, 10, 1, 0);
	w[0x100 + 1] = eor_x(10, 10, 16, 0);
	w[0x100 + 2] = NOP;
	w[0x100 + 3] = eor_x(10, 0, 0, 1);
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "cache_getImp's taken");
	/* left: the same EORs elsewhere in the cache (0x25d834b28: after eor x3, x8, x20; sub x10, x2, x3; sub x16, x16, x15) */
	memset(w, 0, sizeof(w));
	w[0x100 - 3] = 0xca140103u;
	w[0x100 - 2] = 0xcb03004au;
	w[0x100 - 1] = 0xcb0f0210u;
	w[0x100] = eor_x(10, 10, 1, 0);
	w[0x100 + 1] = eor_x(10, 10, 16, 0);
	w[0x100 + 2] = 0xd29854f0u;
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "another EOR pair taken");

	/* left: each word of the sequence other than it is */
	struct { int word; uint32_t to; const char *what; } wrong[] = {
		{ -3, 0xa8ff25b0u /* ldp x16, x9 */, "the LDP's first register" },
		{ -3, 0xa8ff29b1u /* ldp x17, x10 */, "the LDP's second" },
		{ -3, 0xa8fe25b1u /* ldp x17, x9, [x13], #-32 */, "the LDP's offset" },
		{ -3, 0xa9ff25b1u /* pre-index */, "the LDP's indexing" },
		{ -2, 0xeb02013fu /* cmp x9, x2 */, "the CMP's selector" },
		{ -2, 0xeb01011fu /* cmp x8, x1 */, "the CMP's register" },
		{ -1, 0x54000080u /* b.eq */, "the condition" },
		{ -1, 0x54ffff81u /* b.ne backwards */, "MISS behind" },
		{ -1, 0x54000021u /* b.ne +1: MISS the hit itself */, "MISS the hit" },
		{ 1, 0xca11014au /* eor x10, x10, x17 */, "the second EOR" },
		{ 2, 0xd61f0200u /* br x16 */, "the branch's register" },
		{ 2, 0xd63f0220u /* blr x17 */, "BLR" },
		{ 3, 0xb4002268u /* cbz x8 */, "MISS's register" },
		{ 3, 0xb5002269u /* cbnz x9 */, "MISS's CBNZ" },
	};
	for (unsigned k = 0; k < sizeof(wrong) / sizeof(wrong[0]); k++) {
		memset(w, 0, sizeof(w));
		normal(w, 0x100, 0x113, true);
		w[0x100 + wrong[k].word] = wrong[k].to;
		CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "%s taken", wrong[k].what);
	}
	/* left: MISS behind the hit, even where a CBZ x9 is there */
	memset(w, 0, sizeof(w));
	normal(w, 0x100, 0x113, true);
	w[0x100 - 1] = b_cond(-4, NE);
	w[0x100 - 5] = cbz_x(9, 0x10);
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "a CBZ x9 behind taken as MISS");
	/* left: the LOOKUP's EOR after the NOP another, and its NOP another */
	memset(w, 0, sizeof(w));
	lookup(w, 0x100, 0xec, true);
	w[0x100 + 3] = eor_x(10, 17, 17, 2);
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "LOOKUP's EOR LSL #2 taken");
	lookup(w, 0x100, 0xec, true);
	w[0x100 + 2] = 0xd503209fu;                             /* (a hint, not NOP) */
	CHECK(gsi_lse_objc_site(w, 0x100, PAGE_WORDS) == 0, "LOOKUP's hint taken");
	/* at the page's ends: what the page cannot see is not taken */
	memset(w, 0, sizeof(w));
	normal(w, 3, 0x113, true);
	CHECK(gsi_lse_objc_site(w, 3, PAGE_WORDS) != 0, "a hit with its LDP the page's first word left");
	CHECK(gsi_lse_objc_site(w + 1, 2, PAGE_WORDS - 1) == 0, "a hit whose LDP is in the page before taken");
	memset(w, 0, sizeof(w));
	normal(w, PAGE_WORDS - 4, 0x13, true);
	CHECK(gsi_lse_objc_site(w, PAGE_WORDS - 4, PAGE_WORDS) != 0, "a hit with MISS the page's last word left");
	CHECK(gsi_lse_objc_site(w, PAGE_WORDS - 4, PAGE_WORDS - 1) == 0, "a hit whose MISS is in the next page taken");
	memset(w, 0, sizeof(w));
	lookup(w, PAGE_WORDS - 12, 0x13, true);
	CHECK(gsi_lse_objc_site(w, PAGE_WORDS - 12, PAGE_WORDS - 2) == 0, "a LOOKUP whose MISS is in the next page taken");
}

/* ---- the code run ------------------------------------------------------------------------------------------------ */

#define RIGHT_IMP_SAYS  0x222u
#define UNCACHED_SAYS   0x111u
#define OTHER_SAYS      0x333u

static sigjmp_buf back;
static volatile uint64_t fault_pc = 1;

static void
on_segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	(void)si;
	fault_pc = ((ucontext_t *)uc)->uc_mcontext.pc;
	siglongjmp(back, 1);
}

/* the code at `code` run with the bucket at x13, the selector at x1, the class at x16: what it leaves in x0 */
static __attribute__((noinline)) uint64_t
enter(void *code, uint64_t *bucket, uint64_t sel)
{
	register uint64_t x0 __asm__("x0") = 0;
	register uint64_t x1 __asm__("x1") = sel;
	register uint64_t x13 __asm__("x13") = (uint64_t)bucket;
	register uint64_t x16 __asm__("x16") = 0x1f6ef1e98u;
	register uint64_t x15 __asm__("x15") = 0x1f6ef1e98u;

	__asm__ volatile("mov x10, #0x800\n\tblr %[c]"
	    : "+r"(x0), "+r"(x1), "+r"(x13), "+r"(x16), "+r"(x15)
	    : [c] "r"(code)
	    : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x14", "x17", "x30", "memory", "cc");
	return x0;
}

/* that, or ~0 if it branched to 0 (~1: a fault elsewhere) */
static uint64_t
run_code(void *code, uint64_t *bucket, uint64_t sel)
{
	fault_pc = 1;
	if (sigsetjmp(back, 1) != 0) {
		return fault_pc == 0 ? ~0ull : ~1ull;
	}
	return enter(code, bucket, sel);
}

static void
run(void)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	uint32_t *page = mmap(NULL, 4 * PAGE_WORDS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED, "mmap");
	if (page == MAP_FAILED) {
		return;
	}
	enum { N_HIT = 0x40, L_HIT = 0x80, UNC = 0x100, IMP = 0x110 };
	for (int made = 0; made < 2; made++) {
		mprotect(page, 4 * PAGE_WORDS, PROT_READ | PROT_WRITE);
		memset(page, 0, 4 * PAGE_WORDS);
		/* objc_msgSend's: its other selector's way (the probe of the next bucket, here an answer) and UNCACHED */
		normal(page, N_HIT, UNC - (N_HIT + 3), true);
		page[N_HIT + 4] = movz_x(0, OTHER_SAYS);
		page[N_HIT + 5] = RET;
		/* objc_msgLookup's: the IMP it would give its caller, in x0 */
		lookup(page, L_HIT, UNC - (L_HIT + 10), true);
		page[L_HIT + 8] = mov_x(0, 17);
		page[L_HIT + 11] = movz_x(0, OTHER_SAYS);
		page[L_HIT + 12] = RET;
		page[UNC] = movz_x(0, UNCACHED_SAYS);
		page[UNC + 1] = RET;
		page[IMP] = movz_x(0, RIGHT_IMP_SAYS);
		page[IMP + 1] = RET;
		if (made) {
			const uint32_t n = gsi_lse_objc_site(page, N_HIT, PAGE_WORDS), l = gsi_lse_objc_site(page, L_HIT, PAGE_WORDS);
			CHECK(n == cbz_x(17, UNC - N_HIT) && l == cbz_x(17, UNC - L_HIT), "made: %08x %08x", n, l);
			page[N_HIT] = n;
			page[L_HIT] = l;
		}
		mprotect(page, 4 * PAGE_WORDS, PROT_READ | PROT_EXEC);
		__builtin___clear_cache((char *)page, (char *)page + 4 * PAGE_WORDS);

		const uint64_t sel = 0x1ff4c5d0fu, imp = (uint64_t)&page[IMP];
		/* (16 bytes aligned, the LDP's post-index leaving x13 below) */
		static uint64_t bucket[2] __attribute__((aligned(16)));
		struct { uint64_t imp, sel; uint64_t normal_was, normal_made, lookup_was, lookup_made; const char *what; } k[] = {
			{ imp, sel, RIGHT_IMP_SAYS, RIGHT_IMP_SAYS, imp, imp, "right" },
			{ 0, sel, ~0ull, UNCACHED_SAYS, 0, UNCACHED_SAYS, "torn: the SEL, its IMP 0" },
			{ imp, 0, UNCACHED_SAYS, UNCACHED_SAYS, UNCACHED_SAYS, UNCACHED_SAYS, "torn: the IMP, its SEL 0" },
			{ imp, sel + 8, OTHER_SAYS, OTHER_SAYS, OTHER_SAYS, OTHER_SAYS, "another selector's" },
		};
		for (unsigned c = 0; c < sizeof(k) / sizeof(k[0]); c++) {
			bucket[0] = k[c].imp;
			bucket[1] = k[c].sel;
			const uint64_t n = run_code(&page[N_HIT - 3], bucket, sel), l = run_code(&page[L_HIT - 3], bucket, sel);
			const uint64_t want_n = made ? k[c].normal_made : k[c].normal_was;
			const uint64_t want_l = made ? k[c].lookup_made : k[c].lookup_was;
			CHECK(n == want_n, "%s, %s: objc_msgSend gave %llx, not %llx", made ? "made" : "as it was", k[c].what,
			    (unsigned long long)n, (unsigned long long)want_n);
			CHECK(l == want_l, "%s, %s: objc_msgLookup gave %llx, not %llx", made ? "made" : "as it was", k[c].what,
			    (unsigned long long)l, (unsigned long long)want_l);
		}
	}
	munmap(page, 4 * PAGE_WORDS);
}

/* ---- torn: the hardware's (not a scenario) ----------------------------------------------------------------------- */

static uint64_t *torn_b;
static size_t torn_n;
static int torn_w;

static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof(s), &s); }

static void *
torn_writer(void *a)
{
	(void)a;
	pin(torn_w);
	for (size_t j = 0; j < torn_n; j++) {
		const uint64_t imp = 0x100000000ull + j * 16, sel = 0x200000000ull + j * 16;
		__asm__ volatile("stp %0, %1, [%2]" :: "r"(imp), "r"(sel), "r"(&torn_b[2 * j]) : "memory");
		for (volatile int k = 0; k < (int)(j & 7); k++) {
		}
	}
	return NULL;
}

static int
torn(int w, int r, int mb)
{
	torn_w = w;
	torn_n = (size_t)mb << 16;
	torn_b = mmap(NULL, torn_n * 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (torn_b == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	pin(r);
	pthread_t t;
	pthread_create(&t, NULL, torn_writer, NULL);
	uint64_t seen_torn = 0, right = 0, other = 0;
	for (size_t j = 0; j < torn_n; j++) {
		uint64_t imp, sel;
		do {
			__asm__ volatile("ldp %0, %1, [%2]" : "=r"(imp), "=r"(sel) : "r"(&torn_b[2 * j]) : "memory");
		} while (sel == 0);
		if (imp == 0) {
			seen_torn++;
		} else if (imp == 0x100000000ull + j * 16 && sel == 0x200000000ull + j * 16) {
			right++;
		} else {
			other++;
		}
	}
	pthread_join(t, NULL);
	printf("torn: writer on %d, reader on %d, %zu buckets: the SEL with its IMP 0 %llu, right %llu, anything else %llu\n",
	    w, r, torn_n, (unsigned long long)seen_torn, (unsigned long long)right, (unsigned long long)other);
	return 0;
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "sites", sites },
	{ "run", run },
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
	if (strcmp(argv[1], "torn") == 0 && argc == 5) {
		return torn(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
	}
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

/*
 * The kernel's atomics of the GSI (gsi/kernel/gsi_atomics.s), assembled from the same file for Linux: run.sh turns
 * its Mach-O names into ELF's (___aarch64_ -> gsi_aarch64_, sym@PAGEOFF -> :lo12:sym). Built for aarch64 and run under
 * qemu-aarch64 with -cpu cortex-a53 (ARMv8.0: the load- and store-exclusive loops alone) and -cpu max (both those and
 * ARMv8.1's instructions). Every helper, every size and order, over values whose upper bits are not the access's,
 * compared with a model: what it returns (zero-extended, as LLVM's callers take it), what the memory holds, and the
 * bytes around it untouched; then four threads on the same words.
 *
 *   gsi_atomics_test SCENARIO       one scenario a process
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS   (1 << 8)
#endif

extern uint8_t gsi_aarch64_have_lse_atomics;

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

/* every helper, as a function of 64-bit arguments and result (what x0 to x4 hold) */
typedef uint64_t (*rmw_fn)(uint64_t value, void *p);
typedef uint64_t (*cas_fn)(uint64_t expected, uint64_t desired, void *p);
typedef __uint128_t (*cas16_fn)(uint64_t elo, uint64_t ehi, uint64_t dlo, uint64_t dhi, void *p);

#define DECLARE_ORDERS(name)                                                                                           \
	extern char gsi_aarch64_##name##_relax[], gsi_aarch64_##name##_acq[], gsi_aarch64_##name##_rel[],              \
	    gsi_aarch64_##name##_acq_rel[];
#define DECLARE_SIZES(op) DECLARE_ORDERS(op##1) DECLARE_ORDERS(op##2) DECLARE_ORDERS(op##4) DECLARE_ORDERS(op##8)
DECLARE_SIZES(ldadd)
DECLARE_SIZES(ldclr)
DECLARE_SIZES(ldeor)
DECLARE_SIZES(ldset)
DECLARE_SIZES(swp)
DECLARE_SIZES(cas)
DECLARE_ORDERS(cas16)

#define ORDERS(name) { gsi_aarch64_##name##_relax, gsi_aarch64_##name##_acq, gsi_aarch64_##name##_rel, \
	gsi_aarch64_##name##_acq_rel }
#define SIZES(op) { ORDERS(op##1), ORDERS(op##2), ORDERS(op##4), ORDERS(op##8) }

enum { ADD, CLR, EOR, SET, SWP, OPS };
static const char *const op_names[OPS] = { "ldadd", "ldclr", "ldeor", "ldset", "swp" };
static void *const rmw[OPS][4][4] = { SIZES(ldadd), SIZES(ldclr), SIZES(ldeor), SIZES(ldset), SIZES(swp) };
static void *const cas[4][4] = SIZES(cas);
static void *const cas16[4] = ORDERS(cas16);
static const char *const order_names[4] = { "relax", "acq", "rel", "acq_rel" };

static const uint64_t values[] = {
	0, 1, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull,
	0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull, 0x0123456789abcdefull, 0xfedcba9876543210ull,
};
#define NVALUES (sizeof(values) / sizeof(values[0]))

static uint8_t memory[64] __attribute__((aligned(16)));
#define AT      16

static uint64_t
mask_of(unsigned size)
{
	return size == 3 ? ~0ull : (1ull << (8 << size)) - 1;
}

static void
fill(uint64_t v, unsigned bytes)
{
	memset(memory, 0xa5, sizeof(memory));
	memcpy(memory + AT, &v, bytes);
}

static uint64_t
value(unsigned bytes)
{
	uint64_t v = 0;

	memcpy(&v, memory + AT, bytes);
	return v;
}

static int
around_untouched(unsigned bytes)
{
	for (unsigned i = 0; i < sizeof(memory); i++) {
		if ((i < AT || i >= AT + bytes) && memory[i] != 0xa5) {
			return 0;
		}
	}
	return 1;
}

static uint64_t
model(unsigned op, uint64_t mem, uint64_t v, uint64_t m)
{
	switch (op) {
	case ADD: return (mem + v) & m;
	case CLR: return mem & ~v & m;
	case EOR: return (mem ^ v) & m;
	case SET: return (mem | v) & m;
	default: return v & m;
	}
}

static void
every_helper(int lse)
{
	long calls = 0;

	gsi_aarch64_have_lse_atomics = (uint8_t)lse;
	for (unsigned size = 0; size < 4; size++) {
		const unsigned bytes = 1u << size;
		const uint64_t m = mask_of(size);

		for (unsigned order = 0; order < 4; order++) {
			for (unsigned i = 0; i < NVALUES; i++) {
				for (unsigned j = 0; j < NVALUES; j++) {
					const uint64_t mem = values[i] & m, v = values[j];

					for (unsigned op = 0; op < OPS; op++) {
						fill(mem, bytes);
						const uint64_t old = ((rmw_fn)rmw[op][size][order])(v, memory + AT);
						calls++;
						CHECK(old == mem && value(bytes) == model(op, mem, v, m) && around_untouched(bytes),
						    "%s%u_%s mem %#llx v %#llx: returned %#llx, memory %#llx", op_names[op], bytes,
						    order_names[order], (unsigned long long)mem, (unsigned long long)v,
						    (unsigned long long)old, (unsigned long long)value(bytes));
					}
					/* cas: expected equal to the memory in the access's bits (the rest not), and not */
					for (int equal = 0; equal < 2; equal++) {
						const uint64_t expected = equal ? mem | (v & ~m) : v;
						const int stores = (expected & m) == mem;

						fill(mem, bytes);
						const uint64_t old = ((cas_fn)cas[size][order])(expected, ~v, memory + AT);
						calls++;
						CHECK(old == mem && value(bytes) == (stores ? ~v & m : mem) && around_untouched(bytes),
						    "cas%u_%s mem %#llx expected %#llx: returned %#llx, memory %#llx", bytes,
						    order_names[order], (unsigned long long)mem, (unsigned long long)expected,
						    (unsigned long long)old, (unsigned long long)value(bytes));
					}
				}
			}
		}
	}
	for (unsigned order = 0; order < 4; order++) {
		for (unsigned i = 0; i < NVALUES; i++) {
			for (int which = 0; which < 3; which++) {
				const uint64_t lo = values[i], hi = values[NVALUES - 1 - i];
				/* equal; the low half differs; the high half differs */
				const uint64_t elo = which == 1 ? lo ^ 1 : lo, ehi = which == 2 ? hi ^ 1 : hi;

				memset(memory, 0xa5, sizeof(memory));
				memcpy(memory + AT, &lo, 8);
				memcpy(memory + AT + 8, &hi, 8);
				const __uint128_t old = ((cas16_fn)cas16[order])(elo, ehi, ~lo, ~hi, memory + AT);
				calls++;
				uint64_t nlo, nhi;
				memcpy(&nlo, memory + AT, 8);
				memcpy(&nhi, memory + AT + 8, 8);
				CHECK((uint64_t)old == lo && (uint64_t)(old >> 64) == hi, "cas16_%s: returned %#llx %#llx",
				    order_names[order], (unsigned long long)(uint64_t)old, (unsigned long long)(old >> 64));
				CHECK(which == 0 ? nlo == ~lo && nhi == ~hi : nlo == lo && nhi == hi, "cas16_%s (%d): memory %#llx "
				    "%#llx", order_names[order], which, (unsigned long long)nlo, (unsigned long long)nhi);
				CHECK(around_untouched(16), "cas16_%s: past the pair", order_names[order]);
			}
		}
	}
	printf("  %ld calls, %s\n", calls, lse ? "ARMv8.1's instructions" : "the exclusive loops");
}

static void
scenario_loops(void)
{
	every_helper(0);
}

static void
scenario_lse(void)
{
	if (!(getauxval(AT_HWCAP) & HWCAP_ATOMICS)) {
		printf("  (the processor has no LSE: left out)\n");
		return;
	}
	every_helper(1);
}

/* four threads on the same words, through each path the processor has */
#define THREADS 4
#define ROUNDS  20000
static uint64_t counter64;
static uint32_t counter32;
static uint16_t counter16;
static uint64_t pair[2] __attribute__((aligned(16)));

static void *
worker(void *arg)
{
	(void)arg;
	for (int i = 0; i < ROUNDS; i++) {
		((rmw_fn)gsi_aarch64_ldadd8_acq_rel)(1, &counter64);
		((rmw_fn)gsi_aarch64_ldadd2_relax)(3, &counter16);
		for (;;) {
			const uint32_t seen = __atomic_load_n(&counter32, __ATOMIC_RELAXED);
			if ((uint32_t)((cas_fn)gsi_aarch64_cas4_acq_rel)(seen, seen + 1, &counter32) == seen) {
				break;
			}
		}
		for (;;) {
			const uint64_t lo = __atomic_load_n(&pair[0], __ATOMIC_RELAXED);
			const uint64_t hi = __atomic_load_n(&pair[1], __ATOMIC_RELAXED);
			const __uint128_t old = ((cas16_fn)gsi_aarch64_cas16_acq_rel)(lo, hi, lo + 1, hi + 2, pair);
			if ((uint64_t)old == lo && (uint64_t)(old >> 64) == hi) {
				break;
			}
		}
	}
	return NULL;
}

static void
threads(int lse)
{
	pthread_t t[THREADS];

	gsi_aarch64_have_lse_atomics = (uint8_t)lse;
	counter64 = counter32 = counter16 = 0;
	pair[0] = pair[1] = 0;
	for (int i = 0; i < THREADS; i++) {
		pthread_create(&t[i], NULL, worker, NULL);
	}
	for (int i = 0; i < THREADS; i++) {
		pthread_join(t[i], NULL);
	}
	CHECK(counter64 == THREADS * ROUNDS && counter32 == THREADS * ROUNDS &&
	    counter16 == (uint16_t)(3 * THREADS * ROUNDS), "%s: %llu %u %u", lse ? "lse" : "loops",
	    (unsigned long long)counter64, counter32, counter16);
	CHECK(pair[0] == THREADS * ROUNDS && pair[1] == 2 * THREADS * ROUNDS, "%s: pair %llu %llu", lse ? "lse" : "loops",
	    (unsigned long long)pair[0], (unsigned long long)pair[1]);
}

static void
scenario_threads(void)
{
	threads(0);
	if (getauxval(AT_HWCAP) & HWCAP_ATOMICS) {
		threads(1);
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "loops", scenario_loops },
	{ "lse", scenario_lse },
	{ "threads", scenario_threads },
};

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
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

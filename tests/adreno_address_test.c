/*
 * The addresses of the GPU's buffers (bsd/dev/board/gpu/adreno_address.c), against a model that knows every granule: no address is given
 * twice, what is given back can be given again, holes join up, and what cannot be remembered is counted as lost. The page tables and the
 * SMMU are stand-ins that note what they are asked for.
 */
#include "fakekernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#define get adreno_get
#define set adreno_set

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t tlb_busy, tlb_writes;
static bool managed = true;
boolean_t pmap_valid_page(ppnum_t pn __unused) { return managed; }
/* what the driver has said since the last mark() */
extern char log_text[];
static size_t marked;
static void mark(void) { marked = strlen(log_text); }
static bool said(const char *text) { return strstr(log_text + marked, text) != NULL; }

uint32_t darwin_test_rd(vm_offset_t address);
void darwin_test_wr(vm_offset_t address, uint32_t value);

#include "board/board.c"
#include "board/adreno_address.c"

const struct adreno_board_profile *adreno_profile;
bool adreno_quiet;
uint32_t gpu_log;
void DarwinGPUStart(void) { }      /* (the far GPU's user clients: adreno_driver_test.c) */
struct bringup_state adreno_bringup = BRINGUP_INITIAL;
struct adreno_is adreno_is;
struct gpu_space adreno_core_space = { .name = "the 3D core", .context = 0 };
struct block adreno_smmu = { "smmu", 0x1000, 0x20000, 0x1000 };

uint32_t
darwin_test_rd(vm_offset_t address)
{
	return address == 0x1000 + 0x4000 + SMMU_CB_TLBSTATUS && tlb_busy != 0 ? (tlb_busy--, 1) : 0;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	(void)address, (void)value;
	tlb_writes++;
}

static unsigned mapped, unmapped, committed;
static uint64_t last_attributes;

bool
adreno_space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	CHECK(space == &adreno_core_space && (address & 4095) == 0, "a page of the core's: %#llx", (unsigned long long)address);
	if (phys == 0 && attributes == 0) {
		unmapped++;
	} else {
		mapped++;
		last_attributes = attributes;
	}
	return true;
}

void adreno_space_commit(struct gpu_space *space __unused) { committed++; }
uint32_t adreno_smmu_context(const struct gpu_space *space __unused) { return 0x4000; }
void adreno_to_memory(vm_offset_t start __unused, vm_size_t size __unused) { }

static uint64_t used, largest, lost;
static uint32_t live, refused;
static unsigned holes, most;
static void
look(void)
{
	darwin_gpu_space(&used, &live, &largest, &holes, &most, &lost, &refused);
}

static void
fresh(const char *arguments)
{
	boot_args = arguments;
	gpu_va = 0;
	gpu_va_used = gpu_va_lost = 0;
	gpu_va_live = gpu_va_refused = 0;
	gpu_va_holes = 0;
	adreno_addresses_start();
}

/* one after another from the bottom, 64 KB at least, and nothing said of it */
static void
in_order(void)
{
	uint64_t a, b, c;

	fresh("");
	a = darwin_gpu_address(1);
	b = darwin_gpu_address(0x10001);
	c = darwin_gpu_address(0x10000);
	CHECK(a == GPU_ADDRESSES_START && b == a + 0x10000 && c == b + 0x20000, "%#llx %#llx %#llx", (unsigned long long)a,
	    (unsigned long long)b, (unsigned long long)c);
	look();
	CHECK(used == 0x40000 && live == 3 && holes == 1 && largest == GPU_ADDRESSES_SIZE - 0x40000, "used %#llx", (unsigned long long)used);
	darwin_gpu_address_free(b, 0x10001);
	CHECK(darwin_gpu_address(0x20000) == b, "the hole that fits is used first");
	darwin_gpu_address_free(a, 1);
	darwin_gpu_address_free(c, 0x10000);
	darwin_gpu_address_free(b, 0x20000);
	look();
	CHECK(used == 0 && live == 0 && holes == 1 && largest == GPU_ADDRESSES_SIZE, "all of it in one piece again");
}

/* the sizes a program may name that are no sizes */
static void
refuses(void)
{
	fresh("");
	CHECK(darwin_gpu_address(0) == 0 && darwin_gpu_address(UINT64_MAX) == 0 && darwin_gpu_address(UINT64_MAX - 0x1ffff) == 0 &&
	    darwin_gpu_address(GPU_ADDRESSES_SIZE + 1) == 0, "given");
	look();
	CHECK(refused == 4 && live == 0 && used == 0, "%u refused", refused);
	CHECK(darwin_gpu_address(GPU_ADDRESSES_SIZE) == GPU_ADDRESSES_START && darwin_gpu_address(1) == 0, "the whole range, and then nothing");
}

/* given back twice: the list stays as it was, and that is said */
static void
twice(void)
{
	uint64_t a;

	fresh("");
	mark();
	a = darwin_gpu_address(0x30000);
	darwin_gpu_address(0x10000);
	darwin_gpu_address_free(a, 0x30000);
	darwin_gpu_address_free(a, 0x30000);
	darwin_gpu_address_free(a + 0x10000, 0x10000);
	look();
	CHECK(live == 1 && used == 0x10000 && holes == 2, "live %u, used %#llx", live, (unsigned long long)used);
	CHECK(said("are free already"), "said");
}

/* gpu_va=2: a granule nobody owns after every buffer */
static void
guarded(void)
{
	uint64_t a, b;

	mark();
	fresh("gpu_va=2");
	a = darwin_gpu_address(0x10000);
	b = darwin_gpu_address(0x10000);
	CHECK(b == a + 0x20000, "%#llx", (unsigned long long)(b - a));
	darwin_gpu_address_free(a, 0x10000);
	darwin_gpu_address_free(b, 0x10000);
	look();
	CHECK(used == 0 && holes == 1, "the guard goes back with its buffer");
	CHECK(said("left unmapped after every buffer"), "said at the start");
}

/* more holes than can be remembered: the addresses are lost and counted, and nobody is given somebody else's */
static void
too_many_holes(void)
{
	enum { N = 2200 };
	static uint64_t address[N];

	fresh("");
	for (unsigned i = 0; i < N; i++) {
		address[i] = darwin_gpu_address(1);
	}
	for (unsigned i = 0; i < N; i += 2) {
		darwin_gpu_address_free(address[i], 1);
	}
	look();
	CHECK(holes == 1024 && most == 1024 && lost == (N / 2 - 1023) * 0x10000ull, "%u holes, %#llx lost", holes, (unsigned long long)lost);
	CHECK(live == N / 2, "%u live", live);
}

/* anything a program does, against a list of who has which granule */
static void
at_random(void)
{
	enum { N = 300 };
	static struct { uint64_t address, size; } buffer[N];
	uint64_t sum = 0;

	fresh("");
	srand(7);
	for (unsigned round = 0; round < 60000; round++) {
		unsigned i = (unsigned)rand() % N;

		if (buffer[i].size != 0) {
			darwin_gpu_address_free(buffer[i].address, buffer[i].size);
			sum -= (buffer[i].size + 0xffff) & ~0xffffull;
			buffer[i].size = 0;
			continue;
		}
		buffer[i].size = 1 + (uint64_t)rand() % (rand() % 4 ? 0x40000 : 0x4000000);
		buffer[i].address = darwin_gpu_address(buffer[i].size);
		if (buffer[i].address == 0) {
			buffer[i].size = 0;
			continue;
		}
		sum += (buffer[i].size + 0xffff) & ~0xffffull;
		for (unsigned j = 0; j < N; j++) {
			if (j != i && buffer[j].size != 0 && buffer[i].address < buffer[j].address + buffer[j].size &&
			    buffer[j].address < buffer[i].address + buffer[i].size) {
				CHECK(false, "round %u: two buffers at %#llx", round, (unsigned long long)buffer[i].address);
				return;
			}
		}
		look();
		if (used != sum) {
			CHECK(false, "round %u: used %#llx, not %#llx", round, (unsigned long long)used, (unsigned long long)sum);
			return;
		}
	}
	for (unsigned i = 0; i < N; i++) {
		if (buffer[i].size != 0) {
			darwin_gpu_address_free(buffer[i].address, buffer[i].size);
		}
	}
	look();
	CHECK(holes == 1 && used == 0 && live == 0 && lost == 0, "one piece again: %u holes", holes);
}

/* the pages behind a buffer: there, read only, and gone, with the SMMU told to forget them */
static void
pages(void)
{
	fresh("");
	CHECK(darwin_gpu_map(GPU_ADDRESSES_START, 0x80000000, false) && last_attributes == PTE_CORE, "%#llx", (unsigned long long)last_attributes);
	CHECK(darwin_gpu_map(GPU_ADDRESSES_START, 0x80000000, true) && last_attributes == (PTE_CORE | PTE_READ_ONLY), "read only");
	managed = false;
	mark();
	darwin_gpu_map(GPU_ADDRESSES_START, 0x1000, false);
	managed = true;
	CHECK(said("a page the kernel does not manage"), "said");
	darwin_gpu_mapped();
	CHECK(mapped == 3 && committed == 1, "the tables out to memory");
	adreno_is.kept = false;
	CHECK(darwin_gpu_unmap(GPU_ADDRESSES_START, 0x4000) && unmapped == 4 && tlb_writes == 0, "the GPU given back: no register touched");
	adreno_is.kept = true;
	tlb_busy = 5;
	CHECK(darwin_gpu_unmap(GPU_ADDRESSES_START, 0x4000) && tlb_writes == 2, "the SMMU asked, and waited for");
	tlb_busy = ~0u;
	mark();
	CHECK(!darwin_gpu_unmap(GPU_ADDRESSES_START, 0x4000) && said("may yet reach them"), "one that does not answer");
	tlb_busy = 0;
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "in_order", in_order }, { "refuses", refuses }, { "twice", twice }, { "guarded", guarded },
		{ "too_many_holes", too_many_holes }, { "at_random", at_random }, { "pages", pages },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}

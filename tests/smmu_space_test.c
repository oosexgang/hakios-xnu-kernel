/*
 * The address spaces behind the SoC's SMMU (bsd/dev/board/soc/smmu_space.c), against a model of the SMMU's megabyte of registers
 * and a walk of the page tables such as the hardware makes: what a device would reach at an address is asked of the tables
 * the context was given, not of the code that wrote them.
 *
 *   smmu_space_test SCENARIO
 */
#include "fakekernel.h"
#include <sys/mman.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/smmu_space.c"

/* ---- the SMMU: 128 pages of 4 KB, then those of the contexts --------------------------------------------------- */

#define SMMU_AT         0x15000000u
#define BANK_AT(n)      (SMMU_AT + (128u + (n)) * 0x1000u)
static uint32_t registers[SMMU_WHOLE / 4];
static unsigned writes;
static bool sync_stuck, deaf;

static uint32_t *
at(uint32_t address)
{
	return &registers[(address - SMMU_AT) / 4];
}

uint32_t
darwin_test_rd(vm_offset_t address)
{
	if (address < SMMU_AT || address >= SMMU_AT + SMMU_WHOLE) {
		CHECK(false, "a read outside the SMMU: %#lx", (unsigned long)address);
		return 0;
	}
	if (address >= BANK_AT(0) && (address & 0xfff) == SMMU_CB_TLBSTATUS) {
		return sync_stuck;
	}
	return *at((uint32_t)address);
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	if (address < SMMU_AT || address >= SMMU_AT + SMMU_WHOLE) {
		CHECK(false, "a write outside the SMMU: %#lx", (unsigned long)address);
		return;
	}
	writes++;
	if (address >= BANK_AT(0) && (address & 0xfff) == SMMU_CB_FSR) {
		*at((uint32_t)address) &= ~value;       /* (what is written is cleared) */
	} else if (!deaf || address >= SMMU_AT + 0x1000) {
		*at((uint32_t)address) = value;
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

/* the kernel's memory: every other 16 KB page of it is far from the one before */
#define SCATTER         (1ull << 47)            /* (no address of the host's has it, and an entry has room for it) */
static bool no_memory;
uint64_t
kvtophys(vm_offset_t va)
{
	return va | ((va >> 14 & 1) ? SCATTER : 0);
}
static void *
behind(uint64_t physical)
{
	return (void *)(uintptr_t)(physical & ~SCATTER);
}

int
kmem_alloc(void *map __unused, vm_offset_t *address, vm_size_t size, int flags __unused, int tag __unused)
{
	void *memory = NULL;

	if (no_memory || posix_memalign(&memory, 0x4000, size) != 0) {
		return KERN_FAILURE;
	}
	memset(memory, 0, size);
	*address = (vm_offset_t)memory;
	return KERN_SUCCESS;
}

static struct darwin_board a_board = { .smmu = { .apps = SMMU_AT } };
const struct darwin_board *darwin_board(void) { return &a_board; }

static char said[4096];
static int __printflike(1, 2)
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	strlcat(said, line, sizeof(said));
	CHECK(length < 400, "a line of %d characters is cut off", length);
	return length;
}

/* match registers 0 and 1 and contexts 0 and 1 are the boot chain's; 2 and up are free, with what was last in them */
static void
an_smmu(void)
{
	memset(registers, 0, sizeof(registers));
	*at(SMMU_AT + SMMU_IDR0) = 16;
	*at(SMMU_AT + SMMU_IDR1) = 6u << 28 | 8;
	for (unsigned n = 0; n < 2; n++) {
		*at(SMMU_AT + SMMU_SMR(n)) = SMMU_SMR_VALID | 0x100 * (n + 1);
		*at(SMMU_AT + SMMU_S2CR(n)) = n;
		*at(BANK_AT(n) + SMMU_CB_SCTLR) = 1;
	}
	for (unsigned n = 2; n < 16; n++) {
		*at(SMMU_AT + SMMU_SMR(n)) = 0x0333 + n;
		*at(SMMU_AT + SMMU_S2CR(n)) = 0x20000 + n;
	}
	writes = 0;
}

/* ---- the device: an access of a stream, through the registers and the tables ------------------------------------- */

#define REFUSED         ~0ull

static uint64_t
reaches(uint32_t stream, uint64_t address, uint64_t *attributes)
{
	const uint64_t *table;
	uint64_t root, entry = 0;

	for (unsigned n = 0; n < 16; n++) {
		const uint32_t smr = *at(SMMU_AT + SMMU_SMR(n)), s2cr = *at(SMMU_AT + SMMU_S2CR(n)), bank = BANK_AT(s2cr & 0xff);

		if (!(smr >> 31) || ((smr ^ stream) & ~(smr >> 16) & 0x7fff) != 0) {
			continue;
		}
		if ((s2cr >> 16 & 3) != 0 || !(*at(bank + SMMU_CB_SCTLR) & 1) || address >> 39 != 0 ||
		    *at(SMMU_AT + 0x1000 + SMMU_CBAR(s2cr & 0xff)) >> 16 != 1 || *at(bank + SMMU_CB_TCR) != SMMU_TCR_39_BITS) {
			return REFUSED;
		}
		root = (uint64_t)*at(bank + SMMU_CB_TTBR0 + 4) << 32 | *at(bank + SMMU_CB_TTBR0);
		CHECK(root >> 48 == (s2cr & 0xff), "tagged with the context's number");
		table = behind(root & 0xffffffffffffull);
		for (unsigned level = 0; level < 3; level++) {
			const uint64_t size = 1ull << (30 - 9 * level);

			entry = table[address >> (30 - 9 * level) & 0x1ff];
			if (!(entry & 1) || (level == 2 && !(entry & 2))) {
				return REFUSED;
			}
			if (level == 2 || !(entry & 2)) {
				if (attributes != NULL) {
					*attributes = entry & ~0x0000fffffffff003ull;
				}
				CHECK((entry & 0x0000fffffffff000ull & (size - 1)) == 0, "an entry of level %u for %#llx", level, entry);
				return (entry & 0x0000fffffffff000ull) | (address & (size - 1));
			}
			table = behind(entry & 0x0000fffffffff000ull);
		}
	}
	return REFUSED;
}

static struct darwin_smmu_space a = { .who = "a", .say = say, .stream = { { 0x482, 0 }, { 0x480, 1 } }, .streams = 2 };
static struct darwin_smmu_space b = { .who = "b", .say = say, .stream = { { 0x1801, 0 } }, .streams = 1 };

/* ---- scenarios ------------------------------------------------------------------------------------------------------ */

/* what a device reaches, by pages, by blocks, and nothing else */
static void
tables(void)
{
	uint64_t attributes = 0;
	vm_offset_t memory;

	an_smmu();
	kmem_alloc(NULL, &memory, 64 * 4096, 0, 0);
	CHECK(darwin_smmu_map_kernel(&a, 0x1fff8000, memory, 64 * 4096, SMMU_MEMORY), "64 pages over the end of a table");
	CHECK(darwin_smmu_map(&a, 0x80000000, 0x80000000, 0x140200000ull, SMMU_MEMORY), "5 GB and 2 MB as they are");
	CHECK(a.table_count == 5, "in five tables, the rest in blocks: %u", a.table_count);
	CHECK(darwin_smmu_map(&a, 0x40000000 + 0x1000, 0x17a10000, 0x1000, SMMU_REGISTERS), "one page of registers");
	CHECK(darwin_smmu_map(&a, 0x50000000, 0x90001000, 0x400000, SMMU_MEMORY), "4 MB whose place allows no block");
	CHECK(darwin_smmu_find(&a) && writes == 0, "found, and nothing written: %u", writes);
	CHECK(darwin_smmu_on(&a) && a.on && a.context == 2, "on, in the lowest free context: %u", a.context);
	for (unsigned page = 0; page < 64; page++) {
		CHECK(reaches(0x482, 0x1fff8000 + 4096 * page + 5, &attributes) == kvtophys(memory + 4096 * page) + 5 &&
		    attributes == SMMU_MEMORY, "page %u", page);
	}
	CHECK(reaches(0x480, 0xfffff123, NULL) == 0xfffff123 && reaches(0x481, 0x1c01ff123ull, NULL) == 0x1c01ff123ull, "the other stream, its mask");
	CHECK(reaches(0x480, 0x1c0200000ull, NULL) == REFUSED && reaches(0x482, 0x7fffffff, NULL) == REFUSED && reaches(0x482, 0, NULL) == REFUSED,
	    "and nothing beside it");
	CHECK(reaches(0x482, 0x40001010, &attributes) == 0x17a10010 && attributes == SMMU_REGISTERS, "registers: %#llx", attributes);
	CHECK(reaches(0x482, 0x50000000 + 0x3ff008, NULL) == 0x90001000 + 0x3ff008, "the last of the 4 MB");
	CHECK(reaches(0x483, 0x80000000, NULL) == REFUSED && reaches(0x1801, 0x80000000, NULL) == REFUSED, "nobody else's stream");
	/* more while it is on; nothing over what is there */
	CHECK(darwin_smmu_map(&a, 0x40002000, 0x17a20000, 0x1000, SMMU_REGISTERS) && reaches(0x482, 0x40002000, NULL) == 0x17a20000, "one more");
	CHECK(!darwin_smmu_map(&a, 0x40002000, 0x17a30000, 0x1000, SMMU_REGISTERS) && reaches(0x482, 0x40002000, NULL) == 0x17a20000, "taken");
	CHECK(!darwin_smmu_map(&a, 0x80001000, 0x17a30000, 0x1000, SMMU_MEMORY), "inside a block");
	CHECK(darwin_smmu_map(&a, 0x40002000, 0x17a20000, 0x1000, SMMU_REGISTERS), "the same again is no fault");
	CHECK(!darwin_smmu_map(&a, 0x40003800, 0x1000, 0x1000, 0) && !darwin_smmu_map(&a, 0x40003000, 0x1000, 0x800, 0) &&
	    !darwin_smmu_map(&a, (1ull << 39) - 0x1000, 0x1000, 0x2000, 0) && !darwin_smmu_map(&a, ~0xfffull, 0, 0x2000, 0), "no pages of ours");
	darwin_smmu_unmap_all(&a);
	CHECK(reaches(0x482, 0x80000000, NULL) == 0x80000000, "not taken away while it is on");
	darwin_smmu_off(&a);
	CHECK(reaches(0x482, 0x80000000, NULL) == REFUSED, "off");
}

/* registers as they were, after one user, and after two that come and go out of order */
static void
put_back_as_found(void)
{
	static uint32_t before[0x1000 / 4];

	an_smmu();
	memcpy(before, registers, sizeof(before));
	darwin_smmu_map(&a, 0x80000000, 0x80000000, 0x40000000, SMMU_MEMORY);
	darwin_smmu_map(&b, 0x10000000, 0x90000000, 0x1000, SMMU_MEMORY);
	CHECK(!darwin_smmu_on(&a), "not before it has been looked for");
	CHECK(darwin_smmu_find(&a) && darwin_smmu_on(&a) && darwin_smmu_find(&b) && darwin_smmu_on(&b), "two at once");
	CHECK(a.context == 2 && b.context == 3 && a.taken[0].match == 2 && a.taken[1].match == 3 && b.taken[0].match == 4, "each its own");
	CHECK(reaches(0x1801, 0x10000004, NULL) == 0x90000004 && reaches(0x1801, 0x80000000, NULL) == REFUSED, "each its own tables");
	CHECK(darwin_smmu_on(&a), "on already");
	darwin_smmu_off(&a);
	CHECK(reaches(0x1801, 0x10000004, NULL) == 0x90000004, "the other goes on");
	CHECK(darwin_smmu_find(&a) && a.context == 2 && darwin_smmu_on(&a), "the first place is free again");
	darwin_smmu_off(&b);
	darwin_smmu_refuse(&a);
	CHECK(reaches(0x482, 0x80000000, NULL) == REFUSED && reaches(0x480, 0x80000000, NULL) == REFUSED && a.on, "sent to fault, still on");
	darwin_smmu_off(&a);
	darwin_smmu_off(&a);
	CHECK(memcmp(before, registers, sizeof(before)) == 0 && !(*at(BANK_AT(2)) & 1) && !(*at(BANK_AT(3)) & 1), "all as it was");
}

/* what cannot be had: somebody's stream, no place, a hypervisor that keeps nothing, an SMMU that does not answer */
static void
refused(void)
{
	static uint32_t before[0x1000 / 4];

	an_smmu();
	darwin_smmu_map(&a, 0x80000000, 0x80000000, 0x40000000, SMMU_MEMORY);
	*at(SMMU_AT + SMMU_SMR(5)) = SMMU_SMR_VALID | 0x7f << 16 | 0x400;
	CHECK(darwin_smmu_find(&a) && a.streams == 2, "a mask that stops short of ours");
	*at(SMMU_AT + SMMU_SMR(5)) = SMMU_SMR_VALID | 0xff << 16 | 0x400;
	writes = 0;
	CHECK(!darwin_smmu_find(&a) && !darwin_smmu_on(&a) && writes == 0, "somebody covers it");
	*at(SMMU_AT + SMMU_S2CR(5)) = 1u << 16;
	CHECK(!darwin_smmu_find(&a), "passing is not what it wants");
	a.pass_will_do = true;
	CHECK(darwin_smmu_find(&a) && a.passed && !a.found && !darwin_smmu_on(&a) && writes == 0, "it will do: nothing to be set up");
	a.pass_will_do = false;

	an_smmu();
	for (unsigned n = 2; n < 15; n++) {
		*at(SMMU_AT + SMMU_SMR(n)) = SMMU_SMR_VALID | 0x600 + n;
	}
	CHECK(!darwin_smmu_find(&a), "one match register for two streams");
	an_smmu();
	for (unsigned n = 2; n < 8; n++) {
		*at(SMMU_AT + SMMU_SMR(n)) = SMMU_SMR_VALID | 0x600 + n;
		*at(SMMU_AT + SMMU_S2CR(n)) = n;
	}
	CHECK(!darwin_smmu_find(&a), "no context");
	an_smmu();
	*at(BANK_AT(2) + SMMU_CB_SCTLR) = 1;
	CHECK(!darwin_smmu_find(&a), "a context switched on that no stream uses");
	an_smmu();
	*at(SMMU_AT + SMMU_SCR0) = 1u << 3;
	CHECK(!darwin_smmu_find(&a), "16 bits of stream");
	an_smmu();
	*at(SMMU_AT + SMMU_IDR1) = 5u << 28 | 8;
	CHECK(!darwin_smmu_find(&a) && writes == 0, "half a megabyte");

	an_smmu();
	memcpy(before, registers, sizeof(before));
	deaf = true;
	CHECK(darwin_smmu_find(&a) && !darwin_smmu_on(&a) && !a.on && !a.found, "a hypervisor that keeps nothing");
	CHECK(memcmp(before, registers, sizeof(before)) == 0 && !(*at(BANK_AT(2)) & 1), "and nothing is left on");
	deaf = false;
	sync_stuck = true;
	CHECK(darwin_smmu_find(&a) && !darwin_smmu_on(&a) && memcmp(before, registers, sizeof(before)) == 0, "a sync that never ends");
	sync_stuck = false;
	CHECK(darwin_smmu_find(&a) && darwin_smmu_on(&a), "and the next time it goes");
}

/* a kernel that ended without a word left the stream on its tables */
static void
left_over(void)
{
	an_smmu();
	darwin_smmu_map(&b, 0x10000000, 0x90000000, 0x1000, SMMU_MEMORY);
	*at(SMMU_AT + SMMU_SMR(6)) = SMMU_SMR_VALID | 0x1801;
	*at(SMMU_AT + SMMU_S2CR(6)) = 5;
	*at(BANK_AT(5) + SMMU_CB_SCTLR) = 1;
	CHECK(!darwin_smmu_find(&b) && writes == 0, "left alone unless the driver says so");
	b.take_over = true;
	CHECK(darwin_smmu_find(&b) && b.left_over && b.context == 5 && b.taken[0].match == 6, "taken over with its context");
	CHECK(reaches(0x1801, 0x10000000, NULL) == REFUSED, "and faulting from here on");
	CHECK(darwin_smmu_on(&b) && reaches(0x1801, 0x10000010, NULL) == 0x90000010, "ours now");
	darwin_smmu_off(&b);
	CHECK(*at(SMMU_AT + SMMU_SMR(6)) == 0 && *at(SMMU_AT + SMMU_S2CR(6)) == SMMU_S2CR_FAULT && *at(BANK_AT(5) + SMMU_CB_SCTLR) == 0,
	    "left invalid, faulting and off");
	*at(SMMU_AT + SMMU_SMR(6)) = SMMU_SMR_VALID | 0x1801;
	*at(SMMU_AT + SMMU_S2CR(6)) = 5;
	CHECK(darwin_smmu_find(&b), "again");
	darwin_smmu_off(&b);
	CHECK(*at(SMMU_AT + SMMU_SMR(6)) == 0 && !b.left_over, "taken over and never switched on: not left on old tables either");
	*at(SMMU_AT + SMMU_SMR(6)) = SMMU_SMR_VALID | 1u << 16 | 0x1800;
	CHECK(!darwin_smmu_find(&b), "covered, but not as ours would be: somebody's");
}

static void
faults(void)
{
	an_smmu();
	darwin_smmu_map(&b, 0x10000000, 0x90000000, 0x1000, SMMU_MEMORY);
	CHECK(!darwin_smmu_faults(&b, "before"), "none while it is off");
	CHECK(darwin_smmu_find(&b) && darwin_smmu_on(&b) && !darwin_smmu_faults(&b, "at first"), "none");
	*at(BANK_AT(b.context) + SMMU_CB_FSR) = 2;
	CHECK(darwin_smmu_faults(&b, "then") && !darwin_smmu_faults(&b, "after"), "one, said once");
	*at(SMMU_AT + SMMU_SGFSR) = 2;
	*at(SMMU_AT + SMMU_SGFSYNR1) = 0x1c00;
	CHECK(!darwin_smmu_faults(&b, "whose"), "a stream nobody knew, and not ours");
	*at(SMMU_AT + SMMU_SGFSYNR1) = 0x1801;
	CHECK(darwin_smmu_faults(&b, "ours") && !darwin_smmu_faults(&b, "after"), "ours, said once");
	no_memory = true;
	CHECK(b.tables_made >= 3, "tables made: %u", b.tables_made);
	for (unsigned n = 0; n < 8; n++) {
		(void)darwin_smmu_map(&b, 0x20000000 + 0x200000ull * n, 0x1000, 0x1000, SMMU_MEMORY);
	}
	CHECK(!darwin_smmu_map(&b, 0x30000000, 0x1000, 0x1000, SMMU_MEMORY), "no memory for a table");
	no_memory = false;
	CHECK(darwin_smmu_map(&b, 0x30000000, 0x1000, 0x1000, SMMU_MEMORY) && reaches(0x1801, 0x30000000, NULL) == 0x1000, "until there is");
	for (unsigned n = 0; n < 200; n++) {
		(void)darwin_smmu_map(&b, 0x40000000 + 0x200000ull * n, 0x1000, 0x1000, SMMU_MEMORY);
	}
	CHECK(b.table_count == SMMU_SPACE_TABLES && reaches(0x1801, 0x10000000, NULL) == 0x90000000, "no more tables than there are places");
	darwin_smmu_off(&b);
	darwin_smmu_unmap_all(&b);
	CHECK(darwin_smmu_map(&b, 0x10000000, 0xa0000000, 0x1000, SMMU_MEMORY) && darwin_smmu_find(&b) && darwin_smmu_on(&b) &&
	    reaches(0x1801, 0x10000000, NULL) == 0xa0000000 && reaches(0x1801, 0x20000000, NULL) == REFUSED, "afresh, on the same memory");
}

/* What a driver asks before it writes anything: who covers its streams, and how much is left. */
static void
shown(void)
{
	const struct darwin_smmu_stream ours[2] = { { 0x1c00, 1 }, { 0x480, 0 } };

	an_smmu();
	said[0] = 0;
	CHECK(darwin_smmu_show("t", say, ours, 2) == 0 && strstr(said, "is on") != NULL && strstr(said, "passes untranslated") != NULL &&
	    strstr(said, "2 of 16 match registers and 2 of 8 contexts are in use, none for this device") != NULL, "%s", said);
	*at(SMMU_AT + SMMU_SMR(5)) = SMMU_SMR_VALID | 0x1c01;            /* (its mask is ours: 1) */
	*at(SMMU_AT + SMMU_S2CR(5)) = 1;
	*at(SMMU_AT + SMMU_SMR(6)) = SMMU_SMR_VALID | 0x80u << 16 | 0x400;       /* (its own covers 0x480) */
	*at(SMMU_AT + SMMU_S2CR(6)) = SMMU_S2CR_FAULT | 7;
	*at(SMMU_AT + SMMU_SCR0) = 1u << 10;
	said[0] = 0;
	CHECK(darwin_smmu_show("t", say, ours, 2) == 2 && strstr(said, "register 5 (stream 0x1c01, mask 0) covers stream 0x1c00: translated") != NULL &&
	    strstr(said, "register 6 (stream 0x400, mask 0x80) covers stream 0x480: made to fault") != NULL &&
	    strstr(said, "4 of 16 match registers and 2 of 8 contexts are in use\n") != NULL, "%s", said);
	/* streams of 16 bits: "valid" is in the other register, and the 16th bit tells two streams apart */
	*at(SMMU_AT + SMMU_SCR0) = 1u << 3 | 1;
	*at(SMMU_AT + SMMU_S2CR(5)) = 1u << 10 | 1;
	said[0] = 0;
	CHECK(darwin_smmu_show("t", say, ours, 2) == 1 && strstr(said, "is OFF") != NULL, "%s", said);
	*at(SMMU_AT + SMMU_SMR(5)) = 0x9c01;
	CHECK(darwin_smmu_show("t", say, ours, 2) == 0 && writes == 0, "another stream; nothing written");
	a_board.smmu.apps = 0;
	CHECK(darwin_smmu_show("t", say, ours, 2) == -1, "no SMMU");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "tables", tables }, { "put_back_as_found", put_back_as_found }, { "refused", refused }, { "left_over", left_over }, { "faults", faults },
		{ "shown", shown },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

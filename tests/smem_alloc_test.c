/*
 * An item made in the memory the SoC's processors share (bsd/dev/board/soc/smem_alloc.h), with the other processors looking
 * on: after every single write another one reads the partition as it does (smem.h), and has to find either what was there
 * before or that and the whole new item -- never half of either. And where the partition or the lock is not as it should
 * be, not a word is written.
 *
 *   smem_alloc_test SCENARIO
 */
#include "fakekernel.h"

#define SIZE            0x10000u
#define PARTITION       0x1000u
#define PARTITION_SIZE  0x2000u
#define LOCK            0x01f43000u

static _Alignas(8) uint8_t bytes[SIZE + 64];    /* (what lies after the area is the canary's) */

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t owner;                          /* the lock: a number, taken while it is zero */
static unsigned tries, writes, let_go_after;    /* let_go_after: another processor gives it back at that try; 0: never */
static void looked_at(void);

static uint32_t
rd(vm_offset_t address)
{
	uint32_t value;

	if (address == LOCK) {
		return owner;
	}
	memcpy(&value, (void *)address, 4);
	return value;
}

static void
wr(vm_offset_t address, uint32_t value)
{
	if (address == LOCK) {
		tries += value != 0;
		if (value != 0 && owner > 1 && let_go_after != 0 && tries >= let_go_after) {
			owner = 0;
		}
		owner = value == 0 ? 0 : owner == 0 ? value : owner;
		return;
	}
	CHECK(owner == 1, "a write without the lock");
	CHECK(address >= (vm_offset_t)bytes + PARTITION && address < (vm_offset_t)bytes + PARTITION + PARTITION_SIZE && !(address & 3),
	    "a write outside the partition: +%#lx", (unsigned long)(address - (vm_offset_t)bytes));
	if (failures == 0) {
		memcpy((void *)address, &value, 4);
		writes++;
		looked_at();
	}
}

#include "board/smem_alloc.h"

static const struct darwin_smem area = { bytes, SIZE };
static struct smem_item before[8], now[8];
static unsigned before_count;

/* what another processor finds, at any moment: the items of before, and then perhaps one more, whole */
static void
looked_at(void)
{
	const unsigned count = darwin_smem_items(&area, PARTITION, 64, now, 8);

	CHECK(count == before_count || count == before_count + 1, "after write %u: %u items", writes, count);
	for (unsigned i = 0; i < before_count; i++) {
		CHECK(memcmp(&now[i], &before[i], sizeof(now[i])) == 0, "after write %u: item %u has changed", writes, before[i].item);
	}
	if (count == before_count + 1) {
		for (uint32_t i = 0; i < now[before_count].size; i++) {
			CHECK(bytes[now[before_count].offset + i] == 0, "after write %u: the new item is seen with a byte %#x in it", writes,
			    bytes[now[before_count].offset + i]);
		}
	}
}

static struct smem_partition *
header(void)
{
	return (struct smem_partition *)(void *)(bytes + PARTITION);
}

static void
partition(void)
{
	static const struct smem_partition empty = { .magic = "$PRT", .host0 = 0, .host1 = 2, .size = PARTITION_SIZE,
		                                     .free_uncached = sizeof(empty), .free_cached = PARTITION_SIZE };

	memset(bytes, 0xaa, SIZE);                      /* (the free room is not zeroes on a phone either) */
	memset(bytes + SIZE, 0xee, 64);
	memcpy(bytes + PARTITION, &empty, sizeof(empty));
	before_count = owner = tries = writes = let_go_after = 0;
	fake_delay_divisor = 1000;
}

static const char *
make(uint16_t item, uint32_t size)
{
	uint32_t holder = 0;
	const char *problem;

	before_count = darwin_smem_items(&area, PARTITION, 64, before, 8);
	problem = darwin_smem_make(&area, LOCK, PARTITION, item, size, &holder);
	CHECK(owner != 1, "the lock is kept");
	for (unsigned i = 0; i < 64; i++) {
		CHECK(bytes[SIZE + i] == 0xee, "a byte behind the area is written");
	}
	return problem;
}

static void
one_after_another(void)
{
	static const uint32_t sizes[] = { 336, 1, 8, 13, 0x900 };

	partition();
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		const char *problem = make((uint16_t)(400 + i), sizes[i]);

		CHECK(problem == NULL, "item %u: %s", 400 + i, problem);
		CHECK(darwin_smem_items(&area, PARTITION, 64, now, 8) == i + 1 && now[i].item == 400 + i && now[i].size == sizes[i],
		    "item %u of %u bytes: found as %u of %u", 400 + i, sizes[i], now[i].item, now[i].size);
	}
	writes = 0;
	CHECK(make(402, 8) != NULL && writes == 0, "one that is there is not made again");
}

/* to the last byte of the room there is, and not one more */
static void
room(void)
{
	const uint32_t most = PARTITION_SIZE - sizeof(struct smem_partition) - sizeof(struct smem_entry);

	partition();
	CHECK(make(7, most + 1) != NULL && writes == 0, "a byte too long: written");
	CHECK(make(7, 0) != NULL && make(7, ~0u) != NULL && make(7, ~0u - 7) != NULL && writes == 0, "no size at all: written");
	CHECK(make(7, most) == NULL && header()->free_uncached == PARTITION_SIZE, "all of it: the mark at %#x", header()->free_uncached);
	CHECK(make(8, 1) != NULL, "and then none");
}

static void
the_lock(void)
{
	const char *problem;

	partition();
	owner = 4;
	problem = make(9, 16);
	CHECK(problem != NULL && strcmp(problem, SMEM_SAYS_LOCKED) == 0 && writes == 0 && owner == 4, "another's lock: not taken, nothing written");
	tries = 0;
	let_go_after = 5;
	CHECK(make(9, 16) == NULL && tries == 5 && owner == 0, "once it is given back: taken, and given back: %u tries", tries);
}

static void
marks(void)
{
	partition();
	CHECK(make(400, 32) == NULL, "one item");
	writes = 0;
	for (unsigned i = 0; i < 9; i++) {
		const struct smem_partition good = *header();
		struct smem_entry *entry = (struct smem_entry *)(void *)(bytes + PARTITION + sizeof(good)), kept = *entry;

		switch (i) {
		case 0: header()->free_uncached = header()->free_cached + 8; break;
		case 1: header()->free_cached = PARTITION_SIZE + 8; break;
		case 2: header()->size = SIZE; break;
		case 3: header()->free_uncached += 8; break;            /* (a mark behind entries that end before it) */
		case 4: header()->free_uncached -= 8; break;
		case 5: header()->free_uncached += 2; break;
		case 6: header()->magic[0] = 0; break;
		case 7: entry->canary = 0; break;
		case 8: entry->size = ~0u; break;
		}
		before_count = 0;
		CHECK(darwin_smem_make(&area, LOCK, PARTITION, 401, 32, &(uint32_t){ 0 }) != NULL && writes == 0, "damage %u: written over", i);
		CHECK(owner == 0, "damage %u: the lock is kept", i);
		*entry = kept;
		*header() = good;
	}
	CHECK(darwin_smem_make(&area, LOCK, 0, 401, 32, &(uint32_t){ 0 }) != NULL && writes == 0, "no partition");
	CHECK(make(401, 32) == NULL, "and as it was, it works");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "one_after_another", one_after_another }, { "room", room }, { "the_lock", the_lock }, { "marks", marks },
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

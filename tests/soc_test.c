/*
 * What the drivers of one SoC share (bsd/dev/board/soc/soc.c), as the whole of it: where things are comes from a SoC file, each is
 * mapped once however many ask, the always-on processor answers behind its mailbox, and nothing is touched whose place the file
 * does not say.
 *
 *   soc_test SCENARIO
 */
#include "fakekernel.h"

#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#define VM_WIMG_WCOMB 6

#define AOSS            0x0c300000u
#define IPCC            0x00408000u
#define SMEM            0x80900000u
#define SMEM_LOCK       0x01f43000u
#define CMD_DB          0x80860000u
#define RSC             0x18220000u
#define BOX             0x100u
#define UP              0x0000ffffu

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "board/board.h"
#include "cmd_db_image.h"
#include "rsc_model.h"

static struct darwin_board the_board = {
	.ipc = { .aoss = AOSS, .ipcc = IPCC, .smem = SMEM, .smem_size = 0x4000, .smem_lock = SMEM_LOCK },
	.rpmh = { .cmd_db = CMD_DB, .cmd_db_size = SIZE, .rsc = RSC, .tcs_offset = 0xd00 },
};
const struct darwin_board *darwin_board(void) { return &the_board; }

static uint8_t shared[0x4000] __attribute__((aligned(8)));
static uint32_t messages[0x400 / 4], lock_owner, others_lock;
static unsigned mapped, taken, elsewhere;
static char heard[64];

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	mapped++;
	return phys;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags)
{
	mapped++;
	CHECK(flags == VM_WIMG_WCOMB, "memory is mapped as memory");
	CHECK(size == (phys == SMEM ? sizeof(shared) : SIZE), "all of it, and no more");
	return phys == SMEM ? (vm_offset_t)shared : phys == CMD_DB ? (vm_offset_t)&image : 0;
}

static bool
in_shared(vm_offset_t address)
{
	return address >= (vm_offset_t)shared && address < (vm_offset_t)shared + sizeof(shared);
}

uint32_t
darwin_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (in_shared(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == SMEM_LOCK) {
		return others_lock != 0 ? others_lock : lock_owner;
	}
	if (address >= AOSS && address < AOSS + sizeof(messages)) {
		return messages[(address - AOSS) / 4];
	}
	if (address == RSC) {
		return 2u << 16;                        /* (RSC_DRV_ID: a sequencer of version 2) */
	}
	if (address >= RSC && address < RSC + 0x10000) {
		return rsc_model_rd(address);
	}
	elsewhere++;
	return 0;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	if (in_shared(address)) {
		CHECK(lock_owner == 1, "the shared memory written without its lock");
		memcpy((void *)address, &value, 4);
	} else if (address == SMEM_LOCK) {
		lock_owner = value;
	} else if (address >= AOSS && address < AOSS + sizeof(messages)) {
		messages[(address - AOSS) / 4] = value;
	} else if (address == IPCC + 0xc) {             /* (IPCC_SEND) the always-on processor is rung, and looks */
		if (messages[0x24 / 4] == UP) {
			messages[0x28 / 4] = UP;
		}
		if (messages[0x2c / 4] == UP) {
			messages[0x14 / 4] = messages[0x30 / 4] = UP;
		}
		if (messages[BOX / 4] != 0) {
			memcpy(heard, &messages[BOX / 4 + 1], sizeof(heard));
			messages[BOX / 4] = 0;
			taken++;
		}
	} else if (address >= RSC && address < RSC + 0x10000) {
		rsc_model_wr(address, value);
	} else {
		elsewhere++;
	}
}

#include "board/soc.c"

static void
as_the_boot_chain_leaves_it(void)
{
	static const uint16_t cx_levels[] = { 0, 48, 64, 128, 256, 384, 416, 0 };
	static const struct resource rails[] = { { "cx.lvl", 0x30000, cx_levels, sizeof(cx_levels) }, { "xo.lvl", 0x30080, NULL, 0 } };

	static const struct resource regulators[] = { { "ldoc2", 0x40200, NULL, 0 }, { "smpb7", 0x40300, NULL, 0 } };

	empty();
	slave(0, CMD_DB_ARC, rails, 2);
	slave(1, CMD_DB_VRM, regulators, 2);
	rsc.base = RSC + 0xd00;
	messages[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	messages[QMP_VERSION / 4] = 1;
	messages[QMP_OUR_BOX / 4] = BOX;
	messages[QMP_OUR_BOX_SIZE / 4] = 0x64 + 4;
}

/* ---- scenarios ---------------------------------------------------------------------------------------- */

/* the first message opens the mailbox, the next finds it open; its registers are mapped once */
static void
a_message(void)
{
	bool was_open = true;

	as_the_boot_chain_leaves_it();
	CHECK(darwin_soc_aop_send("{class: image}", true) != NULL && mapped == 0 && taken == 0, "on the way out nothing is opened any more");
	CHECK(darwin_soc_aop_send("{class: image}", false) == NULL && taken == 1 && strcmp(heard, "{class: image}") == 0, "heard: %s", heard);
	CHECK(darwin_soc_aop_send("{class: ddr}", false) == NULL && taken == 2, "and the next");
	CHECK(mapped == 2, "%u mappings", mapped);
	CHECK(darwin_soc_aop_open(&was_open) == NULL && was_open && mapped == 2, "open, and was");
	lck_mtx_lock(&darwin_aop_mailbox_lock);         /* (whoever the panic stopped has it) */
	CHECK(darwin_soc_aop_send("{class: image, val: off}", true) == NULL && taken == 3, "on the way out, without a lock");
	CHECK(elsewhere == 0, "%u registers of nobody", elsewhere);
}

/* an item made under the hardware's lock, which another processor may have */
static void
an_item(void)
{
	struct smem_partition *partition = (struct smem_partition *)(void *)(shared + 0x1000);
	uint32_t holder = 9;

	memcpy(partition->magic, "$PRT", 4);
	partition->host1 = 2;
	partition->size = 0x1000;
	partition->free_uncached = sizeof(*partition);
	partition->free_cached = 0x1000;
	CHECK(darwin_soc_smem().at == shared && darwin_soc_smem().size == sizeof(shared) && mapped == 1, "the area, mapped once");
	others_lock = 13;
	CHECK(darwin_soc_smem_make(0x1000, 428, 256, &holder) != NULL && holder == 13 && partition->free_uncached == sizeof(*partition),
	    "processor %u has the lock: nothing is written", holder);
	others_lock = 0;
	CHECK(darwin_soc_smem_make(0x1000, 428, 256, &holder) == NULL && lock_owner == 0, "made, the lock given back");
	CHECK(partition->free_uncached == sizeof(*partition) + sizeof(struct smem_entry) + 256, "its mark: %#x", partition->free_uncached);
}

/* a rail's level is the first at or above the one asked for */
static void
a_rail(void)
{
	uint32_t address = 0;

	as_the_boot_chain_leaves_it();
	CHECK(darwin_soc_cmd_db() == DB && darwin_soc_cmd_db() == DB && mapped == 1, "the list, mapped once");
	CHECK(darwin_soc_rail("cx.lvl", 384, &address) == 5 && address == 0x30000, "that level");
	CHECK(darwin_soc_rail("cx.lvl", 200, &address) == 4, "the next above");
	CHECK(darwin_soc_rail("cx.lvl", 0, &address) == 0, "off");
	CHECK(darwin_soc_rail("cx.lvl", 500, &address) == -1 && address == 0x30000, "higher than it goes, but a rail");
	CHECK(darwin_soc_rail("mss.lvl", 0, &address) == -1 && address == 0, "no such rail");
	DB->magic[0] = 0;
	CHECK(darwin_soc_cmd_db() == NULL && darwin_soc_rail("cx.lvl", 0, &address) == -1, "not such a list: not read");
}

/* a regulator on and off again; a request that is not answered is one to be given back, one that was not sent is not */
static void
a_regulator(void)
{
	uint32_t voted = 0;

	as_the_boot_chain_leaves_it();
	CHECK(darwin_soc_regulator_off(&voted, false) == NULL && rsc.writes == 0, "nothing to give back");
	CHECK(darwin_soc_regulator_on("ldoc2", 1800, &voted) == NULL && voted == 0x40200 && rsc.triggers == 1 && rsc.sends == 3, "on");
	CHECK(rsc.sent[0].address == 0x40200 && rsc.sent[0].data == 1800 && rsc.sent[1].address == 0x40204 && rsc.sent[1].data == 1 &&
	    rsc.sent[2].address == 0x40208 && rsc.sent[2].data == 7, "its voltage, its enable, its mode");
	CHECK(darwin_soc_regulator_off(&voted, false) == NULL && voted == 0 && rsc.sends == 4 && rsc.sent[3].address == 0x40204 &&
	    rsc.sent[3].data == 0, "off: the enable alone");
	CHECK(darwin_soc_regulator_on("smpb7", 1352, &voted) == NULL && rsc.sends == 6, "a switching regulator's mode is not an LDO's");
	voted = 0;
	CHECK(darwin_soc_regulator_on("cx.lvl", 1800, &voted) != NULL && darwin_soc_regulator_on("ldoc9", 1800, &voted) != NULL &&
	    voted == 0 && rsc.triggers == 3, "a rail is no regulator, and there is no ldoc9");
	rsc.busy = true;
	CHECK(darwin_soc_regulator_on("ldoc2", 1800, &voted) != NULL && voted == 0 && rsc.triggers == 3, "the slots are busy: not sent");
	rsc.busy = false;
	rsc.deaf = true;
	CHECK(darwin_soc_regulator_on("ldoc2", 1800, &voted) != NULL && voted == 0x40200, "no answer: in force, perhaps");
	CHECK(darwin_soc_regulator_off(&voted, false) != NULL && voted == 0x40200, "nor to its withdrawal: it can be asked again");
	rsc.deaf = false;
	lck_mtx_lock(&darwin_rsc_lock);                 /* (whoever the panic stopped has it) */
	CHECK(darwin_soc_regulator_off(&voted, true) == NULL && voted == 0 && soc_leaving, "on the way out, without a lock, not sleeping");
	CHECK(elsewhere == 0 && rsc.elsewhere == 0 && rsc.changed_while_sent == 0 && mapped == 2, "%u mappings", mapped);
}

/* a SoC file that does not say: nothing is mapped, nothing read */
static void
unsaid(void)
{
	uint32_t holder, address;
	bool was_open;

	memset(&the_board, 0, sizeof(the_board));
	CHECK(darwin_soc_smem().at == NULL && darwin_soc_smem().size == 0, "no shared memory");
	CHECK(darwin_soc_smem_make(0x1000, 428, 256, &holder) != NULL, "no item");
	CHECK(darwin_soc_aop_open(&was_open) != NULL && darwin_soc_aop_send("{class: image}", false) != NULL, "no mailbox");
	CHECK(darwin_soc_cmd_db() == NULL && darwin_soc_rail("cx.lvl", 0, &address) == -1, "no list");
	CHECK(darwin_soc_rpmh_ask(&address, &address, 1, false) != NULL && darwin_soc_rpmh_address("ldoc2") == 0, "nobody to ask");
	CHECK(mapped == 0 && elsewhere == 0, "%u mappings, %u accesses", mapped, elsewhere);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_message", a_message }, { "an_item", an_item }, { "a_rail", a_rail },
		{ "a_regulator", a_regulator }, { "unsaid", unsaid },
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

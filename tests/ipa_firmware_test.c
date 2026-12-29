/*
 * The IPA made ready before the modem starts (bsd/dev/board/modem/ipa_firmware.c), against a model of its registers, of its memory and of the
 * SMMU's; RPMh, the image's loader (bsd/dev/board/soc/mdt_loader.c, which has a test of its own) and the data path are this test.
 *
 *   ipa_firmware_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define VM_WIMG_IO 2
#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/board.h"

/* ---- the registers: the IPA's, its shared memory, the GSI's, the SMMU's megabyte -------------------------------------------------- */

#define IPA_AT          0x01e40000u
#define SHARED_AT       0x01e50000u
#define GSI_AT          0x01e04000u
#define EE0_AT          (GSI_AT + 0x12000u)
#define IRAM_AT         0x01e1f000u
#define SMMU_AT         0x15000000u
static uint32_t ipa[0x1000 / 4], shared[0x4000 / 4], ee0[0x1000 / 4], gsi[0xc000 / 4], iram[0x1000 / 4], smmu[0x100000 / 4];
static bool clock_on;
static unsigned mapped;                         /* for a while, and not taken down yet */

static const struct stretch { uint32_t at, size; uint32_t *words; } stretches[] = {
	{ IPA_AT, sizeof(ipa), ipa }, { SHARED_AT, sizeof(shared), shared }, { EE0_AT, sizeof(ee0), ee0 }, { GSI_AT, sizeof(gsi), gsi },
	{ IRAM_AT, sizeof(iram), iram }, { SMMU_AT, sizeof(smmu), smmu },
};

static uint32_t *
word_at(vm_offset_t address)
{
	static uint32_t nowhere;

	for (unsigned i = 0; i < sizeof(stretches) / sizeof(stretches[0]); i++) {
		if (address >= stretches[i].at && address < stretches[i].at + (vm_offset_t)stretches[i].size) {
			CHECK(clock_on || stretches[i].words == smmu, "%#lx touched with the IPA's clock off", (unsigned long)address);
			return &stretches[i].words[(address - stretches[i].at) / 4];
		}
	}
	CHECK(false, "nothing is at %#lx", (unsigned long)address);
	return &nowhere;
}

uint32_t darwin_test_rd(vm_offset_t address) { return *word_at(address); }

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	*word_at(address) = word_at(address) >= smmu && word_at(address) < smmu + 0x40000 &&
	    ((address & 0xfff) == 0x7f4 || (address & 0xfff) == 0x58) ? 0 : value;
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int flags __unused) { mapped++; return phys; }
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) { mapped--; }
uint64_t kvtophys(vm_offset_t va) { return va; }

static struct darwin_board the_board = {
	.ipa = { .registers = IPA_AT, .shared = SHARED_AT, .gsi = GSI_AT, .imem = 0x146a8000 },
	.modem = { .ipa_memory = 0x8b710000, .ipa_memory_size = 0xa000, .ipa_firmware = "yupik_ipa_fws" },
	.smmu = { .apps = SMMU_AT, .ipa_stream = { 0x480, 0 }, .ipa_uc_stream = { 0x482, 0 } } };
const struct darwin_board *darwin_board(void) { return &the_board; }

#include "board/smmu_space.c"
lck_mtx_t darwin_smmu_lock;
#undef tell
#undef say
#include "board/ipa_firmware.c"

/* ---- RPMh, and the driver's side ------------------------------------------------------------------------------------------------------- */

static char log_text[16384];
static unsigned buses_on;
static bool no_clock;

static int __printflike(1, 0)
note(const char *format, va_list list)
{
	const size_t at = strlen(log_text);

	return vsnprintf(log_text + at, sizeof(log_text) - at, format, list);
}

int
darwin_mpss_say(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	note(format, list);
	va_end(list);
	return 0;
}

int
darwin_mpss_tell(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	note(format, list);
	va_end(list);
	return 0;
}

uint32_t
darwin_soc_rpmh_address(const char *name)
{
	static const char *const names[] = { "", "IP0", "SN8", "SH0", "MC0", "ACV" };

	for (uint32_t i = 1; i < 6; i++) {
		if (strcmp(name, names[i]) == 0) {
			return i;
		}
	}
	CHECK(false, "%s", name);
	return 0;
}

const char *
darwin_soc_rpmh_ask(const uint32_t *addresses, const uint32_t *values, unsigned count, bool leaving __unused)
{
	const bool on = (values[0] & 1u << 29) != 0;

	CHECK(count == 1 && (values[0] & 1u << 30) != 0 && (values[0] & 0x3fff) == (on ? 0x3fffu : 0), "%#x", values[0]);
	if (addresses[0] == 1 && on && no_clock) {
		return "no answer";
	}
	if (addresses[0] == 1) {
		clock_on = on;
	} else {
		buses_on = on ? buses_on | 1u << addresses[0] : buses_on & ~(1u << addresses[0]);
	}
	return NULL;
}

int32_t
darwin_mpss_trustzone(const char *what __unused, uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused,
    uint64_t second __unused, uint64_t third __unused, uint64_t fourth __unused, uint64_t *answer __unused)
{
	CHECK(false, "the loader's, not asked here");
	return -1;
}

/* ---- the image's loader: which of its steps fails ------------------------------------------------------------------------------------- */

static unsigned fails_at;                       /* 1 reading, 2 the header, 3 the place, 4 the start; 0: none */
static unsigned image_stops, images_held;
static uint8_t microcode[64];

bool
darwin_mdt_read(struct darwin_mdt_image *i, const char *root, const char *name)
{
	CHECK(clock_on && strcmp(root, "fw") == 0 && strcmp(name, "image/yupik_ipa_fws") == 0 && i->memory == 0x8b710000 &&
	    i->memory_size == 0xa000 && i->pas == 15, "%s", name);
	if (fails_at == 1) {
		return false;
	}
	for (unsigned b = 0; b < sizeof(microcode); b++) {
		microcode[b] = (uint8_t)(b + 1);
	}
	i->segment[0].entry = (struct elf_segment){ .vaddr = IRAM_AT, .file_size = sizeof(microcode), .memory_size = sizeof(microcode) };
	i->segment[0].file = (struct darwin_firmware){ .data = microcode, .size = sizeof(microcode) };
	i->segment[1].entry = (struct elf_segment){ .vaddr = 0x02000000, .memory_size = 0x100 };
	i->segments = 2;
	images_held++;
	return true;
}
bool darwin_mdt_introduce(struct darwin_mdt_image *i) { i->introduced = fails_at != 2; return fails_at != 2; }
bool darwin_mdt_place(struct darwin_mdt_image *i __unused) { return fails_at != 3; }
bool
darwin_mdt_start(struct darwin_mdt_image *i __unused)
{
	memcpy(iram, microcode, sizeof(microcode));
	shared[IPA_UC_RESPONSE / 4] = 1;
	ipa[IPA_SHARED_MEM_SIZE / 4] = (0x800 / 8) << 16 | 0x3000 / 8;
	return fails_at != 4;
}
bool
darwin_mdt_stop(struct darwin_mdt_image *i)
{
	CHECK(clock_on, "stopped with its clock off");
	i->introduced = false;
	image_stops++;
	return true;
}
void
darwin_mdt_release(struct darwin_mdt_image *i)
{
	images_held -= i->segments != 0;
	i->segments = 0;
}

/* ---- the data path --------------------------------------------------------------------------------------------------------------------------- */

static unsigned data_set_up, data_stopped, attached;

bool
darwin_ipa_data_setup(void)
{
	CHECK(ipa[IPA_ROUTE / 4] != 0 && ipa_space.on, "after the IPA itself");
	data_set_up++;
	return true;
}
void darwin_ipa_data_stop(bool leaving __unused) { CHECK(clock_on, "its poll reads registers"); data_stopped++; }
void darwin_cell_attach(void) { attached++; }

/* ---- scenarios ------------------------------------------------------------------------------------------------------------------------------- */

/* The SMMU as the hypervisor leaves it: eight match registers, three of them taken. */
static void
begin(const char *arguments)
{
	boot_args = arguments;
	log_text[0] = 0;
	smmu[SMMU_IDR0 / 4] = 8;
	smmu[SMMU_IDR1 / 4] = 6u << 28 | 8;
	for (unsigned n = 0; n < 3; n++) {
		smmu[SMMU_SMR(n) / 4] = 1u << 31 | n;
		smmu[SMMU_S2CR(n) / 4] = n;
	}
	smmu[SMMU_S2CR(3) / 4] = smmu[SMMU_S2CR(4) / 4] = 2u << 16;
}

static uint32_t
local(uint32_t at)
{
	return shared[(0x800 + at) / 4];
}

static void
made_ready(void)
{
	begin("");
	memset(shared, 0x55, sizeof(shared));
	CHECK(darwin_ipa_firmware_load() && clock_on && buses_on == 0x3c && ipa_space.on, "%s", log_text);
	CHECK(darwin_ipa_memory_at() == 0x800 && strstr(log_text, "TRUSTZONE HAS PUT IT THERE") != NULL, "%s", log_text);
	CHECK(local(IPA_MEM_FIRST - 12) == 0x55555555 && local(IPA_MEM_FIRST - 4) == 0xdeadbeef, "the microcontroller's own area left alone, to the first canaries");
	CHECK(local(IPA_MEM_V4_FILTER_HASHED) == 0 && local(IPA_MEM_END - 8) == 0 && shared[0x3800 / 4] == 0x55555555, "the rest zeroed, to its end");
	CHECK(local(IPA_MEM_V4_FILTER - 4) == 0xdeadbeef && local(IPA_MEM_V4_FILTER - 8) == 0xdeadbeef && local(IPA_MEM_V4_FILTER - 12) == 0 &&
	    local(IPA_MEM_END - 4) == 0xdeadbeef, "the canaries");
	CHECK(ipa[0x1e8 / 4] == 0x800 + IPA_MEM_MODEM_PROC_CONTEXT && ipa[IPA_ROUTE / 4] == 0x1120052 && (ipa[IPA_QSB_MAX_WRITES / 4] & 15) == 12,
	    "the registers");
	CHECK(data_set_up == 1 && attached == 1 && mapped == 0 && images_held == 0, "the data path after them; nothing held");
	CHECK(gsi[GSI_CFG / 4] == 0 && gsi[GSI_MCS_CFG / 4] == 0, "the GSI left to TrustZone");
	darwin_ipa_firmware_stop(false);
	CHECK(data_stopped == 1 && image_stops == 1 && !ipa_space.on && !clock_on && buses_on == 0, "all of it over");
}

/* Where the local memory is said to be is not inside what is mapped, or is not told because of a switch. */
static void
switches(void)
{
	begin("modem_ipa_quiet=1 modem_ipa_bus_off=1 modem_ipa_gsi_enable=1");
	memset(shared, 0x55, sizeof(shared));
	CHECK(darwin_ipa_firmware_load() && buses_on == 0 && strstr(log_text, "hw_state") == NULL, "%s", log_text);
	CHECK(darwin_ipa_memory_at() == 0x800 && local(IPA_MEM_V4_FILTER_HASHED) == 0 && shared[IPA_MEM_V4_FILTER_HASHED / 4] == 0x55555555,
	    "found without being said");
	CHECK(gsi[GSI_CFG / 4] == 0x205 && gsi[GSI_MCS_CFG / 4] == 1, "the GSI on by hand");
	darwin_ipa_firmware_stop(false);
	begin("modem_ipa_raw=1 modem_ipa_smmu_off=1");
	ipa[IPA_ROUTE / 4] = 0;
	CHECK(darwin_ipa_firmware_load() && !ipa_space.on && ipa[IPA_ROUTE / 4] == 0 && data_set_up == 1, "left raw");
	memory_at = 0x1004;
	memset(shared, 0x55, sizeof(shared));
	ipa_memory_init();
	CHECK(shared[0x1004 / 4] == 0x55555555 && shared[0x3ffc / 4] == 0x55555555 && strstr(log_text, "left as it is") != NULL, "not inside");
	darwin_ipa_firmware_stop(false);
}

static void
undone(void)
{
	for (fails_at = 1; fails_at <= 4; fails_at++) {
		begin("");
		image_stops = 0;
		CHECK(!darwin_ipa_firmware_load() && !clock_on && buses_on == 0 && !ipa_space.on && images_held == 0 && mapped == 0, "step %u: %s",
		    fails_at, log_text);
		CHECK(image_stops == (fails_at > 2), "step %u: forgotten by TrustZone if it has taken it", fails_at);
	}
	fails_at = 0;
	no_clock = true;
	CHECK(!darwin_ipa_firmware_load() && buses_on == 0 && !ipa_space.on, "without its clock nothing is touched");
	no_clock = false;
	the_board.modem.ipa_firmware = NULL;
	CHECK(!darwin_ipa_firmware_load() && !clock_on, "a board file that does not name it");
	CHECK(data_set_up == 0 && attached == 0, "no data path");
}

/*
 * The IPA's two streams through one context of the SMMU, each with a match register of its own; memory is where it is; on the
 * way back to the loader all is put back without a lock, which may be held for good there.
 */
static void
streams(void)
{
	const uint32_t *const bank = &smmu[(128 + 3) * 0x1000 / 4];
	const uint64_t *root;

	begin("");
	the_board.smmu.ipa_uc_stream[0] = 0;
	ipa_space_on();
	CHECK(!ipa_space.on && strstr(log_text, "ipa-uc-stream") != NULL, "a SoC file that does not name a stream: said, nothing set up");
	the_board.smmu.ipa_uc_stream[0] = 0x482;
	ipa_space_on();
	CHECK(ipa_space.on && ipa_space.context == 3, "on: %s", log_text);
	CHECK(smmu[SMMU_SMR(3) / 4] == (1u << 31 | 0x480) && smmu[SMMU_SMR(4) / 4] == (1u << 31 | 0x482) && smmu[SMMU_S2CR(3) / 4] == 3 &&
	    smmu[SMMU_S2CR(4) / 4] == 3, "each stream its register, with the mask 0, to the one context");
	root = (const uint64_t *)(uintptr_t)(bank[SMMU_CB_TTBR0 / 4] | (uint64_t)(bank[SMMU_CB_TTBR0 / 4 + 1] & 0xffff) << 32);
	for (unsigned gigabyte = 2; gigabyte < 10; gigabyte++) {
		CHECK(root[gigabyte] == ((uint64_t)gigabyte << 30 | SMMU_MEMORY | 1), "gigabyte %u as it is: %#llx", gigabyte, root[gigabyte]);
	}
	CHECK(root[1] == 0 && root[10] == 0 && (root[0] & 3) == 3, "nothing beside DDR and the SoC's own memory");
	lck_mtx_lock(&darwin_smmu_lock);                /* (held by whoever the panic stopped) */
	clock_on = true;
	darwin_ipa_firmware_stop(true);
	CHECK(smmu[SMMU_SMR(3) / 4] == 0 && smmu[SMMU_S2CR(3) / 4] == 2u << 16 && smmu[SMMU_SMR(4) / 4] == 0 && !(bank[0] & 1), "put back");
	CHECK(clock_on, "no call to RPMh is waited for there");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "made_ready", made_ready }, { "switches", switches }, { "undone", undone }, { "streams", streams },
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

/*
 * A processor's firmware from its files to its start (drivers/board/mdt_loader.c): the files, TrustZone and the processor's memory are this
 * test. (What a header may say is workbench/mdt_test.c's.)
 *
 *   mdt_loader_test SCENARIO
 */
#include "fakekernel.h"
#include "board/mdt_loader.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char log_text[8192];
static int __printflike(1, 2)
say(const char *format, ...)
{
	const size_t at = strlen(log_text);
	va_list list;

	va_start(list, format);
	vsnprintf(log_text + at, sizeof(log_text) - at, format, list);
	va_end(list);
	return 0;
}

/* ---- the files: p.mdt, p.b01 (the hashes'), p.b02 and p.b03 -------------------------------------------------------------- */

#define MEMORY          0x86700000u
#define ROOM            0x8000u
#define HASHES          200u
static uint8_t header[0x2000], segment_2[0x123], segment_3[0x40], hashes_file[HASHES];
static uint64_t header_size;
static unsigned files_out;                      /* read and not given back yet */
static const char *missing;                     /* the file there is not */
static uint32_t shorter;                        /* and what p.b03 lacks */

bool
darwin_firmware_read(struct darwin_firmware *file, const char *root, const char *name, uint64_t most)
{
	*file = (struct darwin_firmware){ 0 };
	CHECK(strcmp(root, "fw") == 0, "%s", root);
	if (missing != NULL && strcmp(name, missing) == 0) {
		return false;
	}
	if (strcmp(name, "p.mdt") == 0) {
		*file = (struct darwin_firmware){ header, header_size, true };
	} else if (strcmp(name, "p.b01") == 0) {
		*file = (struct darwin_firmware){ hashes_file, sizeof(hashes_file), true };
	} else if (strcmp(name, "p.b02") == 0) {
		*file = (struct darwin_firmware){ segment_2, sizeof(segment_2), true };
	} else if (strcmp(name, "p.b03") == 0) {
		*file = (struct darwin_firmware){ segment_3, sizeof(segment_3) - shorter, true };
	} else {
		CHECK(false, "%s", name);
		return false;
	}
	CHECK(file->size <= most, "%s", name);
	files_out++;
	return true;
}

void
darwin_firmware_release(struct darwin_firmware *file)
{
	files_out -= file->data != NULL;
	*file = (struct darwin_firmware){ 0 };
}

const char *
darwin_firmware_from(const struct darwin_firmware *file __unused)
{
	return "from the test";
}

static void
entry(uint32_t i, uint32_t type, uint32_t flags, uint32_t offset, uint32_t paddr, uint32_t file_size, uint32_t memory_size)
{
	const struct elf_segment s = { .type = type, .offset = offset, .paddr = paddr, .file_size = file_size, .memory_size = memory_size,
		.flags = flags };

	memcpy(header + MDT_ELF_HEADER + MDT_SEGMENT * i, &s, sizeof(s));
}

/* Five segments as an audio DSP's has them: the headers, the hashes (0x1000 in the whole ELF, packed behind the table here), two of files
 * and one that is only cleared. Their addresses count from `at'. */
#define TABLE_END       (MDT_ELF_HEADER + 5 * MDT_SEGMENT)
static void
files(uint32_t at, uint32_t flags)
{
	memset(header, 0, sizeof(header));
	memcpy(header, "\177ELF\1\1\1", 7);
	header[28] = MDT_ELF_HEADER;
	header[42] = MDT_SEGMENT;
	header[44] = 5;
	entry(0, 0, 7u << 24, 0, 0, TABLE_END, 0);
	entry(1, 0, 2u << 24, 0x1000, at + 0x7000, HASHES, 0x1000);
	entry(2, 1, flags, 0x3000, at, sizeof(segment_2), 0x1000);
	entry(3, 1, flags, 0x4000, at + 0x1000, sizeof(segment_3), sizeof(segment_3));
	entry(4, 1, flags, 0x5000, at + 0x2000, 0, 0x2345);
	for (unsigned i = 0; i < HASHES; i++) {
		header[TABLE_END + i] = hashes_file[i] = (uint8_t)(i + 1);
	}
	header_size = TABLE_END + HASHES;
	memset(segment_2, 0x22, sizeof(segment_2));
	memset(segment_3, 0x33, sizeof(segment_3));
	missing = NULL;
	shorter = 0;
	log_text[0] = 0;
}

/* ---- the memory, and TrustZone ------------------------------------------------------------------------------------------- */

static uint8_t dsp_memory[ROOM + PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
static bool no_map;
static unsigned maps;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags __unused)
{
	CHECK((phys == MEMORY || phys == MEMORY + 0x2000) && size <= ROOM, "%#lx, %#lx bytes", (unsigned long)phys, (unsigned long)size);
	if (no_map) {
		return 0;
	}
	maps++;
	return (vm_offset_t)dsp_memory + (phys & PAGE_MASK);
}

void
ml_io_unmap(vm_offset_t address, vm_size_t size)
{
	CHECK(address == (vm_offset_t)dsp_memory && (size & PAGE_MASK) == 0 && size != 0, "the whole pages it lies in");
	maps--;
}

static uint8_t metadata[PAGE_SIZE];
static bool metadata_held, no_memory;

int
kmem_alloc(void *map __unused, vm_offset_t *address, vm_size_t size, int flags __unused, int tag __unused)
{
	CHECK(!metadata_held && size == sizeof(metadata), "a page at a time");
	if (no_memory) {
		return 1;
	}
	memset(metadata, 0, sizeof(metadata));
	metadata_held = true;
	*address = (vm_offset_t)metadata;
	return 0;
}

void
kmem_free(void *map __unused, vm_offset_t address, vm_size_t size)
{
	CHECK(metadata_held && address == (vm_offset_t)metadata && size == sizeof(metadata), "what was taken");
	metadata_held = false;
}

uint64_t kvtophys(vm_offset_t va) { return va; }

static uint64_t refused;                        /* the call TrustZone says no to */
static uint64_t told_size, the_memory = MEMORY;
static unsigned starts, stops;

static int32_t
trustzone(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	CHECK(first == 7 && what != NULL, "image %llu", (unsigned long long)first);
	*answer = 0;
	if (function == SCM_PAS_INIT_IMAGE) {
		CHECK(arguments == SCM_VALUE_AND_BUFFER && second == (uint64_t)(vm_offset_t)metadata && metadata_held, "its page");
		CHECK(memcmp(metadata, header, TABLE_END) == 0 && metadata[TABLE_END] == 1 &&
		    metadata[TABLE_END + HASHES - 1] == (uint8_t)HASHES && metadata[TABLE_END + HASHES] == 0, "the table, then the hashes");
	} else if (function == SCM_PAS_MEM_SETUP) {
		CHECK(arguments == SCM_THREE_VALUES && second == the_memory, "the place");
		told_size = third;
	} else if (function == SCM_PAS_AUTH_AND_RESET) {
		CHECK(arguments == SCM_ONE_VALUE && metadata_held && maps == 0, "the header still there, the memory left alone");
		starts++;
	} else {
		CHECK(function == SCM_PAS_SHUTDOWN && arguments == SCM_ONE_VALUE, "%#llx", (unsigned long long)function);
		stops++;
	}
	if (function == refused) {
		*answer = 1;
	}
	return 0;
}

static struct darwin_mdt_image image = { .who = "test", .what = "the DSP", .say = say, .loud = say, .trustzone = trustzone, .pas = 7,
	.memory = MEMORY, .memory_size = ROOM };

static bool
nothing_held(void)
{
	return files_out == 0 && !metadata_held && maps == 0 && image.segments == 0;
}

/* ---- scenarios --------------------------------------------------------------------------------------------------------------- */

static void
check_memory(void)
{
	CHECK(dsp_memory[0] == 0x22 && dsp_memory[0x122] == 0x22 && dsp_memory[0x123] == 0 && dsp_memory[0xfff] == 0, "the first, cleared behind its file");
	CHECK(dsp_memory[0x1000] == 0x33 && dsp_memory[0x103f] == 0x33 && dsp_memory[0x1040] == 0xee, "the second, and no further");
	CHECK(dsp_memory[0x1fff] == 0xee && dsp_memory[0x2000] == 0 && dsp_memory[0x4344] == 0 && dsp_memory[0x4345] == 0xee, "the third, cleared");
}

static void
started(void)
{
	files(MEMORY, 0);
	memset(dsp_memory, 0xee, sizeof(dsp_memory));
	CHECK(!darwin_mdt_introduce(&image) && !darwin_mdt_place(&image) && !darwin_mdt_start(&image) && starts == 0, "nothing read yet");
	CHECK(darwin_mdt_read(&image, "fw", "p") && image.segments == 3 && image.size == 0x5000 && files_out == 3, "%s", log_text);
	CHECK(!darwin_mdt_start(&image), "not introduced");
	CHECK(darwin_mdt_introduce(&image) && told_size == 0x5000, "%s", log_text);
	CHECK(!darwin_mdt_start(&image) && starts == 0, "not in its place");
	CHECK(darwin_mdt_place(&image) && maps == 0, "%s", log_text);
	check_memory();
	darwin_mdt_release_files(&image);
	CHECK(files_out == 0 && metadata_held && image.placed, "the files alone");
	CHECK(darwin_mdt_start(&image) && starts == 1 && nothing_held(), "%s", log_text);
	CHECK(!darwin_mdt_start(&image) && starts == 1, "once");
	CHECK(darwin_mdt_stop(&image) && stops == 1, "stopped");
	/* and again, all of the memory told of */
	image.whole_memory = true;
	CHECK(darwin_mdt_read(&image, "fw", "p") && darwin_mdt_read(&image, "fw", "p") && files_out == 3, "read twice, held once");
	CHECK(darwin_mdt_introduce(&image) && darwin_mdt_introduce(&image) && told_size == ROOM, "all of it");
	CHECK(darwin_mdt_place(&image) && darwin_mdt_start(&image) && starts == 2, "%s", log_text);
	darwin_mdt_release(&image);
	darwin_mdt_release(&image);
	CHECK(nothing_held(), "everything given back");
}

/* Its addresses are not this phone's: an image that may be moved is, another is refused. */
static void
moved(void)
{
	files(0x1000, MDT_RELOCATABLE);
	memset(dsp_memory, 0xee, sizeof(dsp_memory));
	CHECK(darwin_mdt_read(&image, "fw", "p") && strstr(log_text, "moved there") != NULL && image.segment[1].entry.paddr == 0x2000 &&
	    image.segment[1].piece.at == 0x1000, "%s", log_text);
	CHECK(darwin_mdt_introduce(&image) && darwin_mdt_place(&image), "%s", log_text);
	check_memory();
	CHECK(darwin_mdt_start(&image), "started");
	files(0x1000, 0);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "not to be moved");
	files(MEMORY + 0x1000, 0);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && strstr(log_text, "lowest") != NULL && nothing_held(), "not at the beginning: %s", log_text);
}

/* Its memory begins inside one of this kernel's pages: TrustZone's are smaller. */
static void
inside_a_page(void)
{
	files(MEMORY + 0x2000, 0);
	memset(dsp_memory, 0xee, sizeof(dsp_memory));
	image.memory = the_memory = MEMORY + 0x2000;
	CHECK(darwin_mdt_read(&image, "fw", "p") && darwin_mdt_introduce(&image) && darwin_mdt_place(&image) && maps == 0, "%s", log_text);
	CHECK(dsp_memory[0x1fff] == 0xee && dsp_memory[0x2000] == 0x22 && dsp_memory[0x3000] == 0x33, "where it begins");
	darwin_mdt_release(&image);
}

/* Where the hashes are: behind the table, in the header's file at their offset, or in a file of their own. */
static void
hashes(void)
{
	files(MEMORY, 0);
	memcpy(header + 0x1000, header + TABLE_END, HASHES);
	memset(header + TABLE_END, 0xaa, 0x1000 - TABLE_END);
	header_size = 0x1000 + HASHES;
	CHECK(darwin_mdt_read(&image, "fw", "p") && darwin_mdt_introduce(&image) && files_out == 3, "at their offset: %s", log_text);
	files(MEMORY, 0);
	header_size = 0x1000 + HASHES - 1;
	CHECK(darwin_mdt_read(&image, "fw", "p") && files_out == 4 && darwin_mdt_introduce(&image), "their own file: %s", log_text);
	darwin_mdt_release(&image);
	CHECK(nothing_held(), "given back");
	header_size = TABLE_END;
	missing = "p.b01";
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "nowhere");
	files(MEMORY, 0);
	entry(0, 0, 2u << 24, 0, 0, HASHES, 0);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "two of them");
	files(MEMORY, 0);
	entry(1, 0, 2u << 24, 0, 0, PAGE_SIZE - TABLE_END + 1, 0);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "more than the page holds");
}

static void
refusals(void)
{
	static const char *const without[] = { "p.mdt", "p.b02", "p.b03" };

	for (unsigned i = 0; i < 3; i++) {
		files(MEMORY, 0);
		missing = without[i];
		CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held() && strstr(log_text, without[i]) != NULL, "%s: %s", without[i], log_text);
	}
	files(MEMORY, 0);
	shorter = 1;
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "a short file");
	files(MEMORY, 0);
	header[44] = 65;
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "too many");
	files(MEMORY, 0);
	entry(4, 1, 0, 0x5000, MEMORY + 0x2000, 0, ROOM - 0x2000 + 1);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held() && strstr(log_text, "not within") != NULL, "past the end");
	files(MEMORY, 0);
	entry(4, 1, 0, 0x5000, MEMORY + 0x103f, 0, 0x100);
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held() && strstr(log_text, "over one") != NULL, "over another");
	files(MEMORY, 0);
	image.memory = 0;
	CHECK(!darwin_mdt_read(&image, "fw", "p") && nothing_held(), "no memory given by the board");
	image.memory = MEMORY;
}

static void
trustzone_says_no(void)
{
	files(MEMORY, 0);
	CHECK(darwin_mdt_read(&image, "fw", "p"), "%s", log_text);
	no_memory = true;
	CHECK(!darwin_mdt_introduce(&image) && !image.introduced, "no page");
	no_memory = false;
	refused = SCM_PAS_INIT_IMAGE;
	CHECK(!darwin_mdt_introduce(&image) && !image.introduced && !metadata_held, "the header");
	refused = SCM_PAS_MEM_SETUP;
	CHECK(!darwin_mdt_introduce(&image) && image.introduced, "the place: the header is taken all the same, to be forgotten");
	refused = 0;
	CHECK(darwin_mdt_introduce(&image), "both");
	no_map = true;
	CHECK(!darwin_mdt_place(&image) && !darwin_mdt_start(&image) && starts == 0, "not mapped: not started");
	no_map = false;
	refused = SCM_PAS_AUTH_AND_RESET;
	CHECK(darwin_mdt_place(&image) && !darwin_mdt_start(&image) && starts == 1 && !metadata_held, "not authentic");
	CHECK(!image.placed && !darwin_mdt_start(&image) && starts == 1, "and not asked again as it is");
	refused = SCM_PAS_SHUTDOWN;
	CHECK(!darwin_mdt_stop(&image) && !image.introduced, "not stopped");
	darwin_mdt_release(&image);
	CHECK(nothing_held(), "given back");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "started", started }, { "moved", moved }, { "inside_a_page", inside_a_page }, { "hashes", hashes }, { "refusals", refusals }, { "trustzone_says_no", trustzone_says_no },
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

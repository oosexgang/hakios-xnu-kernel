/*
 * The kernel's image as darwin-launcher reads it (gsi/host/image.c), compiled as it is: a small Mach-O made here,
 * whole, then with one thing wrong at a time and cut every eight bytes. Its file ends where memory that may be read
 * does, so that a read past it is the end of the test.
 *
 *   gsi_image_test                 the test
 *   gsi_image_test KERNEL.GSI      what is read of a kernel
 */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include "image.h"
#include "gsi_boot.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char said[512];

void
say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vsnprintf(said, sizeof(said), format, ap);
	va_end(ap);
}

/* ---- the image: __TEXT_EXEC with __gsi_gate, __DATA larger than the file has of it, a thread, two symbols ---- */

#define TEXT            GSI_KERNEL_LINK
#define DATA            (GSI_KERNEL_LINK + 0x8000)
#define CODE_AT         0x400
#define DATA_AT         0x600
#define SYMBOLS_AT      0x700
#define NAMES_AT        0x740
#define SIZE            0x758

static struct made {
	uint32_t header[8];
	struct segment {
		uint32_t cmd, cmdsize; char name[16];
		uint64_t vmaddr, vmsize, fileoff, filesize;
		uint32_t maxprot, initprot, nsects, flags;
	} text;
	struct { char name[16], segment[16]; uint64_t addr, size; uint32_t rest[8]; } gate;
	struct segment data;
	struct { uint32_t cmd, cmdsize, flavor, count; uint64_t x[33], more; } thread;
	struct { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; } symtab;
} whole;

static uint8_t *file_end;               /* (what follows cannot be read) */
static struct kernel_image image;

static void
made(void)
{
	whole = (struct made){
		.header = { 0xFEEDFACF, 0x0100000c, 0, 2, 4, sizeof(whole) - 32, 0, 0 },
		.text = { 0x19, sizeof(whole.text) + sizeof(whole.gate), "__TEXT_EXEC", TEXT, 0x4000, CODE_AT, 0x200, 5, 5, 1, 0 },
		.gate = { "__gsi_gate", "__TEXT_EXEC", TEXT + 0x100, 0x40, { 0 } },
		.data = { 0x19, sizeof(whole.data), "__DATA", DATA, 0x4000, DATA_AT, 0x100, 3, 3, 0, 0 },
		.thread = { .cmd = 5, .cmdsize = sizeof(whole.thread), .flavor = 6, .count = 68 },
		.symtab = { 2, sizeof(whole.symtab), SYMBOLS_AT, 2, NAMES_AT, SIZE - NAMES_AT },
	};
	whole.thread.x[32] = TEXT + 0x10;
}

/* the image's first n bytes read */
static bool
reads(size_t n)
{
	static uint8_t all[SIZE];
	const struct { uint32_t strx; uint8_t type, sect; uint16_t desc; uint64_t value; } symbols[2] = {
		{ 1, 0x0f, 1, 0, TEXT + 0x10 }, { 7, 0x0f, 1, 0, TEXT + 0x100 } };

	memcpy(all, &whole, sizeof(whole));
	memset(all + CODE_AT, 0xc0, 0x200);
	memset(all + DATA_AT, 0xda, 0x100);
	memcpy(all + SYMBOLS_AT, symbols, sizeof(symbols));
	memcpy(all + NAMES_AT, "\0start\0gsi_gate_enter\0\0\0", SIZE - NAMES_AT);
	memcpy(file_end - n, all, n);
	said[0] = 0;
	return image_read(&image, file_end - n, n, "it");
}

/* one of the image's numbers made another, for one reading */
#define WRONG(field, value, why) do { \
	made(); \
	whole.field = (value); \
	CHECK(!reads(SIZE), #field " " #value " is taken"); \
	CHECK(strstr(said, why) != NULL, #field " " #value ": %s", said); \
} while (0)

static void
past(int sig)
{
	static const char text[] = "FAIL: read past the image's end\n";

	(void)sig;
	(void)!write(2, text, sizeof(text) - 1);
	_exit(1);
}

static int
tell(const char *path)
{
	FILE *f = fopen(path, "rb");
	uint64_t address, named = 0;
	long n;

	if (f == NULL || fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0) {
		perror(path);
		return 2;
	}
	uint8_t *file = malloc((size_t)n);
	rewind(f);
	if (file == NULL || fread(file, 1, (size_t)n, f) != (size_t)n) {
		perror(path);
		return 2;
	}
	fclose(f);
	if (!image_read(&image, file, (size_t)n, path)) {
		fputs(said, stderr);
		return 1;
	}
	for (uint32_t i = 0; i < image.nsyms; i++) {
		named += image_symbol(&image, i, &address) != NULL;
	}
	printf("entry %#llx, code %#llx-%#llx, gate %#llx-%#llx, to %#llx, %llu of %u symbols\n", (unsigned long long)image.entry,
	    (unsigned long long)image.text_lo, (unsigned long long)image.text_hi, (unsigned long long)image.gate_lo,
	    (unsigned long long)image.gate_hi, (unsigned long long)image.hi, (unsigned long long)named, image.nsyms);
	return 0;
}

int
main(int argc, char **argv)
{
	static uint8_t memory[0x10000];
	const size_t page = (size_t)sysconf(_SC_PAGESIZE);
	uint8_t *m = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint64_t address = 0;
	const char *name;

	if (argc > 1) {
		return tell(argv[1]);
	}
	mprotect(m + page, page, PROT_NONE);
	file_end = m + page;
	signal(SIGSEGV, past);
	signal(SIGBUS, past);

	made();
	CHECK(reads(SIZE), "%s", said);
	CHECK(image.entry == TEXT + 0x10 && image.text_lo == TEXT && image.text_hi == TEXT + 0x4000, "its code");
	CHECK(image.gate_lo == TEXT + 0x100 && image.gate_hi == TEXT + 0x140 && image.hi == DATA + 0x4000, "its gate and end");
	name = image_symbol(&image, 1, &address);
	CHECK(name != NULL && strcmp(name, "gsi_gate_enter") == 0 && address == TEXT + 0x100, "its symbols");
	memset(memory, 0x11, sizeof(memory));
	image_place(&image, memory);
	CHECK(memory[TEXT - GSI_KERNEL_BASE] == 0xc0 && memory[TEXT - GSI_KERNEL_BASE + 0x1ff] == 0xc0 &&
	    memory[TEXT - GSI_KERNEL_BASE + 0x200] == 0x11, "its code in the memory");
	CHECK(memory[DATA - GSI_KERNEL_BASE + 0xff] == 0xda && memory[DATA - GSI_KERNEL_BASE + 0x100] == 0x11, "its data");

	/* cut anywhere: refused as long as a segment is not whole, and never read past the end */
	for (size_t n = 0; n < DATA_AT + 0x100; n += 8) {
		CHECK(!reads(n), "%zu bytes of it are taken for the kernel", n);
	}
	for (size_t n = DATA_AT + 0x100; n < SIZE; n += 8) {
		CHECK(reads(n) && image.nsyms == 0 && strstr(said, "without names"), "%zu bytes, its symbols cut: %s", n, said);
	}

	WRONG(header[0], 0xfeedface, "not a 64-bit Mach-O");
	WRONG(header[4], 5, "load command");
	WRONG(header[5], 0xfffffff0, "not all of it");
	WRONG(text.cmdsize, 0, "load command");
	WRONG(text.cmdsize, sizeof(whole.text) + sizeof(whole.gate) + 4, "load command");
	WRONG(text.nsects, 0x40000000, "sections");
	WRONG(text.vmaddr, GSI_KERNEL_LINK - 0x4000, "outside");
	WRONG(data.vmaddr, 0xffffffffffffc000, "outside");
	WRONG(data.vmsize, 0xfffffff000000000, "outside");
	WRONG(data.filesize, 0x4001, "not all of it");
	WRONG(data.fileoff, 0xffffffffffffff80, "not all of it");
	WRONG(thread.x[32], DATA, "not in its code");
	WRONG(gate.addr, DATA, "not in its code");
	WRONG(gate.size, 0x4000, "not in its code");
	WRONG(thread.cmd, 6, "not a GSI's kernel");
	made();
	whole.symtab.nsyms = 0x10000000;
	CHECK(reads(SIZE) && image.nsyms == 0, "more symbols than there are");
	made();
	whole.symtab.strsize = 0x12;            /* (its last name is cut) */
	CHECK(reads(SIZE) && image.nsyms == 0, "names that do not end");

	fprintf(stderr, "gsi_image_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}

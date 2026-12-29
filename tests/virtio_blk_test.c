/*
 * An emulator's disk (bsd/dev/board/storage/virtio_blk.c, on bsd/dev/board/virtio/virtio.c), read as a file system and a program read it, against a
 * model that does what the device does with a request's pieces (fakekernel/virtio_model.h).
 *
 *   virtio_blk_test SCENARIO
 */
#include "fakekernel.h"
#include "virtio_model.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#pragma GCC diagnostic ignored "-Wformat"
#define DARWIN_MMIO_TEST 1
#include "board/board.c"
#undef printf
#undef say
static char kernel_said[4096];
static int
kernel_printf(const char *format, ...)
{
	va_list list;
	const size_t at = strlen(kernel_said);
	int length;

	va_start(list, format);
	length = vsnprintf(kernel_said + at, sizeof(kernel_said) - at, format, list);
	va_end(list);
	return length;
}
#define printf kernel_printf
#include "board/virtio.c"
/* (the ten seconds a read is given are a fifth of one here) */
#define clock_interval_to_deadline(interval, scale, deadline) clock_interval_to_deadline((interval), (scale) / 50, (deadline))
#include "board/virtio_blk.c"
#undef clock_interval_to_deadline
#undef printf

/* ---- the disk: each byte says where it is --------------------------------------------------------------------------------- */

#define SECTORS         1000u
static bool silent, bad_status, rw_sim;
static uint8_t disk_buf[SECTORS * 512];
static unsigned requests, most_pieces, flushes;
static uint8_t
byte_at(uint64_t offset)
{
	return (uint8_t)(offset ^ offset >> 8 ^ offset >> 16);
}

static void
serve(uint16_t first)
{
	const struct model_descriptor *piece = model_piece(0, first);
	const struct { uint32_t type, reserved; uint64_t sector; } *asked = (const void *)(uintptr_t)piece->address;
	uint64_t at = asked->sector * 512;
	uint32_t written = 0;
	unsigned pieces = 1;

	if (rw_sim && asked->type == 4) {
		flushes++;
		piece = model_piece(0, piece->next);
		CHECK(piece->flags == 2 && piece->length == 1, "flush status");
		*(uint8_t *)(uintptr_t)piece->address = bad_status ? 1 : 0;
		requests++;
		model_return(0, first, 1);
		return;
	}
	CHECK(piece->length == 16 && piece->flags == 1 && (asked->type == 0 || (rw_sim && asked->type == 1)),
	    "a request: type %u, %u bytes, flags %#x", asked->type, piece->length, piece->flags);
	for (piece = model_piece(0, piece->next); piece->flags & 1; piece = model_piece(0, piece->next), pieces++) {
		if (asked->type == 1) {
			CHECK(piece->flags == 1 && pieces < 64, "a piece to write out: flags %#x", piece->flags);
			memcpy(disk_buf + at, (const void *)(uintptr_t)piece->address, piece->length);
			at += piece->length;
		} else {
			CHECK(piece->flags == 3 && pieces < 64, "a piece to write into: flags %#x", piece->flags);
			for (uint32_t i = 0; i < piece->length; i++) {
				((uint8_t *)(uintptr_t)piece->address)[i] = rw_sim ? disk_buf[at++] : byte_at(at++);
			}
			written += piece->length;
		}
	}
	CHECK(at <= SECTORS * 512, "past the end of the disk: %llu", (unsigned long long)at);
	CHECK(piece->flags == 2 && piece->length == 1, "last the status");
	*(uint8_t *)(uintptr_t)piece->address = bad_status ? 1 : 0;
	most_pieces = pieces > most_pieces ? pieces : most_pieces;
	requests++;
	model_return(0, first, written + 1);
}

static void
model_notified(uint32_t queue)
{
	uint16_t first;

	while (!silent && model_take(queue, &first)) {
		serve(first);
	}
}

static void
start(void)
{
	boot_args = "virtio_blk=1";
	model.kind = 2;
	model.config[0] = SECTORS;
	darwin_virtio_blk_init();
}

static bool
right(const uint8_t *bytes, uint64_t offset, size_t size)
{
	for (size_t i = 0; i < size; i++) {
		if (bytes[i] != byte_at(offset + i)) {
			return false;
		}
	}
	return true;
}

/* as a file system reads: whole, across pages, more than one request takes, up to the end and over it */
static void
read_whole(void)
{
	static uint8_t bytes[SECTORS * 512 + 4096];
	uint32_t size = 0, writable = 1;
	size_t resid = 0;
	uint64_t count = 0;

	start();
	CHECK(strstr(kernel_said, "/dev/rvblk0 in slot 3, 1000 sectors") != NULL, "%s", kernel_said);
	CHECK(fake_disk_ioctl("rvblk0", DKIOCGETBLOCKSIZE, &size) == 0 && size == 512 &&
	    fake_disk_ioctl("rvblk0", DKIOCGETBLOCKCOUNT, &count) == 0 && count == SECTORS &&
	    fake_disk_ioctl("rvblk0", DKIOCISWRITABLE, &writable) == 0 && writable == 0, "%u, %llu, %u", size, (unsigned long long)count, writable);
	CHECK(fake_disk_read("rvblk0", 0, bytes, SECTORS * 512, &resid) == 0 && resid == 0 && right(bytes, 0, SECTORS * 512), "all of it, resid %zu",
	    resid);
	CHECK(requests == 8, "64 KB a request: %u", requests);
	CHECK(fake_disk_read("rvblk0", 7, bytes + 512, 40000 / 512 * 512, &resid) == 0 && right(bytes + 512, 7 * 512, 40000 / 512 * 512), "across pages");
	CHECK(fake_disk_read("rvblk0", SECTORS - 2, bytes, 4096, &resid) == 0 && resid == 4096 - 1024 && right(bytes, (SECTORS - 2) * 512, 1024),
	    "over the end: resid %zu", resid);
	CHECK(fake_disk_read("rvblk0", SECTORS, bytes, 512, &resid) == 0 && resid == 512, "at the end: nothing");
	CHECK(fake_disk_read("rvblk0", SECTORS + 1, bytes, 512, &resid) == EINVAL, "past it: an error");
	CHECK(most_pieces <= 2 + 64 * 1024 / PAGE_SIZE + 1 && model_faults == 0, "%u pieces, %u faults", most_pieces, model_faults);
}

/* as a program reads the raw node: whole sectors, anywhere, to the end */
static void
read_raw(void)
{
	static uint8_t bytes[200 * 1024];
	size_t done = 0;

	start();
	CHECK(fake_dev_pread("rrvblk0", bytes, sizeof(bytes), 512 * 3, &done) == 0 && done == sizeof(bytes) && right(bytes, 512 * 3, done), "%zu", done);
	CHECK(fake_dev_pread("rrvblk0", bytes, 4096, (SECTORS - 1) * 512, &done) == 0 && done == 512, "to the end: %zu", done);
	CHECK(fake_dev_pread("rrvblk0", bytes, 100, 0, &done) == EINVAL && fake_dev_pread("rrvblk0", bytes, 512, 100, &done) == EINVAL, "whole sectors");
	fake_uiomove_calls = 0;
	fake_uiomove_fault_at = 2;
	CHECK(fake_dev_pread("rrvblk0", bytes, 130 * 1024 / 512 * 512, 0, &done) == EFAULT, "a buffer that is not the program's");
}

/* an error of the device's is the reader's; no answer at all, and nothing more is asked of it */
static void
goes_wrong(void)
{
	static uint8_t bytes[4096];
	size_t resid = 0;

	start();
	bad_status = true;
	CHECK(fake_disk_read("rvblk0", 0, bytes, 512, &resid) == EIO && resid == 512, "a bad sector: resid %zu", resid);
	bad_status = false;
	CHECK(fake_disk_read("rvblk0", 0, bytes, 512, &resid) == 0, "the next is read");
	fake_delay_divisor = 1000;
	silent = true;
	CHECK(fake_disk_read("rvblk0", 0, bytes, 512, &resid) == EIO && strstr(kernel_said, "the disk is given up on") != NULL, "%s", kernel_said);
	silent = false;
	requests = 0;
	CHECK(fake_disk_read("rvblk0", 0, bytes, 512, &resid) == ENXIO && requests == 0, "given up on");
	darwin_virtio_blk_quiesce();
	CHECK(model.status == 0, "reset: it finishes nothing into the next kernel's memory");
}

/* a device told to read that answers another request first: that is not taken for the answer */
static void
another_first(void)
{
	static uint8_t bytes[512];
	size_t resid = 0;

	start();
	model_return(0, 9, 0);
	model_return(0, 4000, 0);
	CHECK(fake_disk_read("rvblk0", 5, bytes, 512, &resid) == 0 && right(bytes, 5 * 512, 512), "its own answer");
}

static void
empty_or_none(void)
{
	uint8_t bytes[512];
	size_t resid;

	boot_args = "virtio_blk=1";
	model.kind = 2;
	darwin_virtio_blk_init();
	CHECK(strstr(kernel_said, "the disk is empty") != NULL && strstr(kernel_said, "no block device on the bus") != NULL, "%s", kernel_said);
	CHECK(fake_disk_read("rvblk0", 0, bytes, 512, &resid) == -1, "no node");
	CHECK(!(model.status & 4), "and the device was not told to begin");
}

static void
write_rw(void)
{
	static uint8_t out[4096], in[4096];
	uint32_t writable = 0;
	size_t resid = 0;

	rw_sim = true;
	memset(disk_buf, 0, sizeof(disk_buf));
	boot_args = "virtio_blk=1 virtio_blk_rw=1";
	model.kind = 2;
	model.config[0] = SECTORS;
	darwin_virtio_blk_init();
	CHECK(fake_disk_ioctl("rvblk0", DKIOCISWRITABLE, &writable) == 0 && writable == 1, "writable");
	CHECK(fake_disk_open("rvblk0", FREAD | FWRITE) == 0, "opened RW");
	for (size_t i = 0; i < sizeof(out); i++) {
		out[i] = (uint8_t)(i * 13 + 7);
	}
	CHECK(fake_disk_write("rvblk0", 4, out, sizeof(out), &resid) == 0 && resid == 0, "wrote 4KB");
	CHECK(fake_disk_read("rvblk0", 4, in, sizeof(in), &resid) == 0 && memcmp(out, in, sizeof(out)) == 0, "read back");
	CHECK(fake_disk_ioctl("rvblk0", DKIOCSYNCHRONIZECACHE, NULL) == 0 && flushes == 1, "flushed");
	{
		uint8_t sync_req[32] = { 0 };
		CHECK(fake_disk_ioctl("rvblk0", DKIOCSYNCHRONIZE, sync_req) == 0 && flushes == 2, "flushed via DKIOCSYNCHRONIZE");
	}
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "read-whole", read_whole },
			  { "read-raw", read_raw },
			  { "goes-wrong", goes_wrong },
			  { "another-first", another_first },
			  { "empty-or-none", empty_or_none },
			  { "write-rw", write_rw } };

	board = "qemu-virt";
	for (unsigned i = 0; argc == 2 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			return failures != 0;
		}
	}
	for (unsigned i = 0; argc == 1 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		puts(scenarios[i].name);
	}
	return argc != 1;
}

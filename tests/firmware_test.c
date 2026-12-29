/*
 * A file of firmware from wherever the phone has it (bsd/dev/board/core/firmware.c): the files in memory, the root file system and its failures
 * are this test.
 *
 *   firmware_test SCENARIO
 */
#define FAKEKERNEL_ROOT
#include "fakekernel.h"
#include <sys/vnode.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void *held;                              /* the driver's memory, one piece at most */
static size_t held_size;
static bool no_memory;
static void *
take(size_t size)
{
	CHECK(held == NULL, "two files at once");
	held = no_memory ? NULL : malloc(size);
	held_size = size;
	return held;
}
static void
give(void *at, size_t size)
{
	CHECK(at == held && size == held_size, "given back as it was taken: %zu of %zu", size, held_size);
	free(at);
	held = NULL;
}
#undef kalloc_data
#undef kfree_data
#define kalloc_data(size, flags)        take(size)
#define kfree_data(at, size)            give((at), (size))
#include "board/firmware.c"

/* ---- the files: a.bin in memory, b.bin on the root, both.bin in either -------------------------------------------------- */

static const uint8_t in_memory[5] = "lent";
static uint8_t on_root[40] = "of the root";
struct fake_vnode { uint64_t size; unsigned references; } file;
vnode_t rootvnode = NULLVP;
static int attribute_error, read_error, read_left;
static char looked_up[300];

const uint8_t *
darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk)
{
	CHECK(strcmp(dir, "fw") == 0 && disk == NULL, "%s", dir);
	if (strcmp(name, "a.bin") != 0 && strcmp(name, "both.bin") != 0) {
		return NULL;
	}
	*size = sizeof(in_memory);
	return in_memory;
}

int
vnode_lookup(const char *path, int flags __unused, vnode_t *vnode, vfs_context_t context __unused)
{
	snprintf(looked_up, sizeof(looked_up), "%s", path);
	if (strstr(path, "/b.bin") == NULL && strstr(path, "/both.bin") == NULL) {
		return ENOENT;
	}
	file.references++;
	*vnode = &file;
	return 0;
}

int
vnode_getattr(vnode_t vnode, struct vnode_attr *attributes, vfs_context_t context __unused)
{
	attributes->va_data_size = vnode->size;
	return attribute_error;
}

int
vnode_put(vnode_t vnode)
{
	vnode->references--;
	return 0;
}

int
vn_rdwr(enum uio_rw rw, vnode_t vnode, caddr_t to, int length, off_t offset, enum uio_seg segment, int flags __unused,
    kauth_cred_t cred __unused, int *left, proc_t proc __unused)
{
	CHECK(rw == UIO_READ && segment == UIO_SYSSPACE && offset == 0 && vnode->references == 1 && (uint64_t)length == vnode->size, "whole");
	memcpy(to, on_root, (size_t)length);
	*left = read_left;
	return read_error;
}

static bool
nothing(struct darwin_firmware *f, const char *root, const char *name, uint64_t most)
{
	memset(f, 0xee, sizeof(*f));
	return !darwin_firmware_read(f, root, name, most) && f->data == NULL && f->size == 0 && !f->ours && held == NULL && file.references == 0;
}

static void
found(void)
{
	struct darwin_firmware f;
	uint64_t size = 0;
	vnode_t root = &(struct fake_vnode){ 0 };

	file.size = 11;
	CHECK(darwin_firmware_read(&f, "fw", "a.bin", 100) && f.data == in_memory && f.size == 5 && !f.ours, "in memory, before there is a root");
	darwin_firmware_release(&f);
	CHECK(f.data == NULL && held == NULL, "only lent");
	CHECK(nothing(&f, "fw", "b.bin", 100) && !darwin_firmware_exists("fw", "b.bin", NULL), "no root yet");
	rootvnode = root;
	CHECK(darwin_firmware_exists("fw", "b.bin", &size) && size == 11 && darwin_firmware_exists("fw", "a.bin", &size) && size == 5 &&
	    !darwin_firmware_exists("fw", "c.bin", &size) &&
	    file.references == 0, "there");
	CHECK(darwin_firmware_read(&f, "fw-audio", "b.bin", 11) && f.size == 11 && f.ours && memcmp(f.data, on_root, 11) == 0, "the root's");
	CHECK(strcmp(looked_up, "/fw-audio/b.bin") == 0 && strstr(darwin_firmware_from(&f), "root") != NULL, "%s", looked_up);
	darwin_firmware_release(&f);
	darwin_firmware_release(&f);
	CHECK(held == NULL && file.references == 0 && strcmp(darwin_firmware_from(&f), "nowhere") == 0, "given back, once");
	CHECK(darwin_firmware_read(&f, "fw", "both.bin", 100) && !f.ours, "memory first");
	CHECK(darwin_firmware_read(&f, "fw", "both.bin", 100) && f.data == in_memory, "as often as one likes");
	CHECK(nothing(&f, NULL, "b.bin", 100), "the root not wanted");
}

static void
not_read(void)
{
	struct darwin_firmware f;
	char name[300];

	rootvnode = &(struct fake_vnode){ 0 };
	file.size = 0;
	CHECK(nothing(&f, "fw", "b.bin", 100), "empty");
	file.size = 12;
	CHECK(nothing(&f, "fw", "b.bin", 11), "too large");
	file.size = 1ull << 32 | 12;
	CHECK(nothing(&f, "fw", "b.bin", ~0ull), "more than can be read at once");
	file.size = 12;
	CHECK(nothing(&f, "fw", "a.bin", 4), "one in memory that is too large, and none on the root");
	attribute_error = EIO;
	CHECK(nothing(&f, "fw", "b.bin", 100), "no attributes");
	attribute_error = 0;
	no_memory = true;
	CHECK(nothing(&f, "fw", "b.bin", 100), "no memory");
	no_memory = false;
	read_left = 1;
	CHECK(nothing(&f, "fw", "b.bin", 100), "a byte short");
	read_left = 0;
	read_error = EIO;
	CHECK(nothing(&f, "fw", "b.bin", 100), "a read error");
	read_error = 0;
	memset(name, 'x', sizeof(name));
	memcpy(name + 240, "/b.bin", 7);
	looked_up[0] = 0;
	CHECK(darwin_firmware_exists("fw", name, NULL) && nothing(&f, "fw-a-little-longer", name, 100) && strstr(looked_up, "longer") == NULL,
	    "a path that does not fit is not looked up cut short");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = { { "found", found }, { "not_read", not_read } };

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

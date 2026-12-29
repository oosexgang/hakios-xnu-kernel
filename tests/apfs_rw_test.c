/*
 * APFS mounted to be written (bsd/miscfs/apfs/apfs_rw*.c over apfs_fsw.c, apfs_bt.c and apfs_w.c: iOS's data volume), as the
 * kernel compiles it, against the file system layer and the disk of tests/fakevfs: files and holes, names, open files
 * removed, attributes, clones, a volume that is full, a disk that fails, and the power gone in the middle.
 *
 *   apfs_rw_test                       the scenarios' names
 *   apfs_rw_test NAME IMAGE [AFTER]    one of them, on a copy in memory of the container in the file IMAGE (one empty
 *                                      volume, tools/apfs/mkapfs.py); what the disk holds at its end goes into AFTER,
 *                                      for another reader to check (apfs_rw_test.sh)
 */
#include "fakevfs/vfs.h"
#include "fakevfs/calls.h"
#include "miscfs/apfs/apfs_rw_internal.h"
#include <sys/unicode.h>

static struct fake_disk disk;
static vnode_t device;
static struct apfs_rwmount *rm;
static size_t memory_before;
static size_t image_size;
static uint8_t *image;

/* (names here are ASCII: sys/unicode.h) */
int
utf8_normalizeOptCaseFoldAndHash(const char *str, size_t str_len, bool case_sens, void (*hash_func)(void *, size_t, void *), void *hash_ctx)
{
	for (size_t i = 0; i < str_len; i++) {
		uint32_t c = (uint8_t)str[i];

		c = !case_sens && c >= 'A' && c <= 'Z' ? c + 32 : c;
		hash_func(&c, sizeof(c), hash_ctx);
	}
	return 0;
}

int
utf8_normalizeOptCaseFoldAndCompare(const char *a, size_t a_len, const char *b, size_t b_len, bool case_sens, bool *are_equal)
{
	*are_equal = a_len == b_len && (case_sens ? strncmp(a, b, a_len) : strncasecmp(a, b, a_len)) == 0;
	return 0;
}

/* ---- the volume ---- */

static int
mounting(void)
{
	static bool started;
	int error;

	if (!started) {
		fake_vfs_start(&apfs_rw_vnodeop_opv_desc);
		started = true;
	}
	memory_before = fake_memory;
	volume = (struct fake_mount){ .disk = &disk };
	error = apfs_rw_mount(&volume, device, "/dev/disk", 0, -1, false, &as_root);
	if (error == 0) {
		rm = RM(&volume);
		CHECK(apfs_rw_root(&volume, &root, &as_root) == 0, "its root");
	}
	return error;
}

static void
mounted(void)
{
	disk = (struct fake_disk){ .data = malloc(image_size), .size = image_size, .block = 4096 };
	memcpy(disk.data, image, image_size);
	device = fake_disk_vnode(&disk);
	CHECK(mounting() == 0, "mounted");
}

static void
unmounted(void)
{
	vnode_put(root);
	CHECK(apfs_rw_unmount(&volume, 0, &as_root) == 0, "unmounted");
	CHECK(fake_vnodes == 0, "%u vnodes left", fake_vnodes);
	CHECK(fake_memory == memory_before, "%zu bytes not given back", fake_memory - memory_before);
}

static void
remounted(void)
{
	unmounted();
	CHECK(mounting() == 0, "mounted again");
}

/* the power gone and the volume mounted again: of what was written since the last flush any part may be there */
static void
crashed(unsigned seed)
{
	fake_vfs_crash(&volume);
	disk.fail_read = disk.fail_write = 0;
	disk.fail_once = false;
	fake_disk_crash(&disk, seed);
	CHECK(mounting() == 0, "mounted after the power was gone (%u)", seed);
}

static int
synced(vnode_t vp)
{
	return VNOP(vp, fsync, .a_vp = vp, .a_waitfor = MNT_WAIT, .a_context = &as_root);
}

/* an open file's vnode by its name, or NULLVP */
static vnode_t
found(vnode_t dir, const char *name)
{
	vnode_t vp = NULLVP;
	int error = look(dir, name, &vp);

	CHECK(error == 0, "%s: %d", name, error);
	return vp;
}

static void
holds(vnode_t vp, uint64_t offset, const uint8_t *data, size_t size, const char *when)
{
	uint8_t *back = malloc(size + 1);
	long n = got(vp, offset, back, size);
	size_t at = 0;

	CHECK(n == (long)size, "%s: %ld bytes of %zu", when, n, size);
	while (n == (long)size && at < size && back[at] == data[at]) {
		at++;
	}
	CHECK(n != (long)size || at == size, "%s: byte %zu is %02x, not %02x", when, at, back[at], data[at]);
	free(back);
}

static uint64_t
free_blocks(void)
{
	return apfs_w_space(&rm->rm_w);
}

/* ---- the scenarios ---- */

static void
files(void)
{
	uint8_t *data = bytes(300000, 1), *zeros = calloc(1, 300000), one[8];
	vnode_t vp;

	mounted();
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 5000, data, 300000, 0) == 300000 && told(vp).va_data_size == 305000, "written");
	holds(vp, 5000, data, 300000, "as written");
	holds(vp, 0, zeros, 5000, "before it");
	CHECK(wrote(vp, 0, "end", 3, IO_APPEND) == 3 && got(vp, 305000, one, 8) == 3 && memcmp(one, "end", 3) == 0, "at the end");
	CHECK(got(vp, 305003, one, 8) == 0, "past the end");
	CHECK(wrote(root, 0, "x", 1, 0) == -EISDIR && got(root, 0, one, 1) == -EISDIR, "a directory's");
	vnode_put(vp);
	fake_evict(vp);
	vp = found(root, "file");
	holds(vp, 5000, data, 300000, "from the disk");
	holds(vp, 305000, (const uint8_t *)"end", 3, "its end from the disk");
	CHECK(wrote(vp, 100001, "middle", 6, 0) == 6, "in the middle");
	memcpy(data + 95001, "middle", 6);
	vnode_put(vp);
	remounted();
	vp = found(root, "file");
	holds(vp, 5000, data, 300000, "mounted again");
	vnode_put(vp);
	unmounted();
}

/* what a file holds between its old end and a write past it, and what that costs */
static void
holes(void)
{
	uint8_t *data = bytes(100000, 2), *zeros = calloc(1, 1 << 20);
	uint64_t before;
	vnode_t vp;

	mounted();
	vp = made(root, "sparse", VREG);
	CHECK(wrote(vp, 0, data, 5000, 0) == 5000, "its beginning");
	CHECK(rw_commit(rm, true) == 0, "committed");
	before = free_blocks();
	CHECK(wrote(vp, 1ull << 30, data, 5000, 0) == 5000, "a gigabyte on, on a volume of 64 MB");
	CHECK(rw_commit(rm, true) == 0, "committed");
	CHECK(told(vp).va_data_size == (1ull << 30) + 5000 && told(vp).va_data_alloc <= 65536, "%llu bytes taken", told(vp).va_data_alloc);
	CHECK(before - free_blocks() < 64, "%llu blocks taken", before - free_blocks());
	holds(vp, 0, data, 5000, "the beginning");
	holds(vp, 5000, zeros, 1 << 20, "after the old end");
	holds(vp, (1ull << 30) - 100000, zeros, 100000, "before the write");
	holds(vp, 1ull << 30, data, 5000, "the end");
	vnode_put(vp);
	remounted();
	vp = found(root, "sparse");
	holds(vp, 0, data, 5000, "the beginning, mounted again");
	holds(vp, 5000, zeros, 1 << 20, "after the old end, mounted again");
	holds(vp, 1ull << 30, data, 5000, "the end, mounted again");
	vnode_put(vp);
	unmounted();
}

/* cut and made longer: what was cut off never comes back, from the page cache or from the disk */
static void
sizes(void)
{
	uint8_t *data = bytes(200000, 3), *zeros = calloc(1, 200000);
	uint64_t before;
	vnode_t vp;

	mounted();
	CHECK(rw_commit(rm, true) == 0, "committed");
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 0, data, 200000, 0) == 200000, "written");
	for (int pass = 0; pass < 2; pass++) {
		if (pass == 1) {
			CHECK(wrote(vp, 0, data, 200000, 0) == 200000, "written again");
			CHECK(rw_commit(rm, true) == 0, "committed");
		}
		CHECK(cut(vp, 20001) == 0 && told(vp).va_data_size == 20001 && cut(vp, 150000) == 0, "cut and made longer");
		holds(vp, 0, data, 20001, "what was kept");
		holds(vp, 20001, zeros, 129999, "what was cut off");
		vnode_put(vp);
		fake_evict(vp);
		vp = found(root, "file");
		holds(vp, 0, data, 20001, "what was kept, from the disk");
		holds(vp, 20001, zeros, 129999, "what was cut off, from the disk");
	}
	/* a mapping writes past the end of the file, inside its last page: that is no part of it, however long it grows */
	CHECK(cut(vp, 20001) == 0, "cut");
	fake_mapped(vp, 16384, true)[20001 - 16384] = 0x77;
	CHECK(cut(vp, 60000) == 0, "made longer");
	holds(vp, 20001, zeros, 39999, "past the old end, by ftruncate");
	CHECK(cut(vp, 20001) == 0, "cut");
	fake_mapped(vp, 16384, true)[20001 - 16384] = 0x77;
	CHECK(wrote(vp, 60000, data, 100, 0) == 100, "written past the end");
	holds(vp, 20001, zeros, 39999, "past the old end, by a write");
	CHECK(cut(root, 0) == EISDIR, "a directory's");
	CHECK(cut(vp, 0) == 0 && told(vp).va_data_alloc == 0, "emptied");
	vnode_put(vp);
	CHECK(removed(root, "file") == 0, "removed");
	CHECK(rw_commit(rm, true) == 0, "committed");
	before = free_blocks();
	remounted();
	CHECK(free_blocks() + 8 >= before, "%llu blocks free, %llu before", free_blocks(), before);
	unmounted();
}

static void
names(void)
{
	vnode_t a, b, dir, sub, other;
	unsigned seen[64] = { 0 };
	off_t position = 0;
	bool end = false;
	char name[300], target[64];
	struct uio uio = { .base = target, .resid = sizeof(target) };

	mounted();
	dir = made(root, "dir", VDIR);
	sub = made(dir, "sub", VDIR);
	a = made(dir, "a", VREG);
	CHECK(wrote(a, 0, "A", 1, 0) == 1, "written");
	CHECK(VNOP(a, link, .a_vp = a, .a_tdvp = sub, .a_cnp = NAME("also", CREATE), .a_context = &as_root) == 0 && told(a).va_nlink == 2, "a second name");
	CHECK(renamed(dir, "a", root, "moved", 0) == 0 && !there(dir, "a") && there(root, "moved"), "moved");
	CHECK(look(sub, "..", &other) == 0 && other == dir, "the directory above");
	vnode_put(other);
	b = made(root, "b", VREG);
	CHECK(wrote(b, 0, "B", 1, 0) == 1, "written");
	CHECK(renamed(root, "moved", root, "b", VFS_RENAME_EXCL) == EEXIST, "not onto one that is there");
	CHECK(renamed(root, "moved", root, "b", VFS_RENAME_SWAP) == 0, "swapped");
	CHECK(look(root, "b", &other) == 0 && other == a, "the other now");
	vnode_put(other);
	CHECK(removed(root, "dir") == ENOTEMPTY && removed(dir, "sub") == ENOTEMPTY, "with something in it");
	CHECK(VNOP(dir, link, .a_vp = dir, .a_tdvp = root, .a_cnp = NAME("no", CREATE), .a_context = &as_root) == EPERM, "a directory's second name");
	memset(name, 'n', 256);
	name[256] = 0;
	CHECK(VNOP(root, create, .a_dvp = root, .a_vpp = &other, .a_cnp = NAME(name, CREATE), .a_context = &as_root) == ENAMETOOLONG, "256 letters");
	vnode_put(made(root, "link", VLNK));
	other = found(root, "link");
	CHECK(VNOP(other, readlink, .a_vp = other, .a_uio = &uio, .a_context = &as_root) == 0 && uio.resid == sizeof(target) - 15 &&
	    memcmp(target, "where/it/points", 15) == 0, "where it points: %zu", sizeof(target) - uio.resid);
	vnode_put(other);
	/* a directory read a piece at a time while half of it goes */
	for (int i = 0; i < 64; i++) {
		snprintf(name, sizeof(name), "%d", i);
		vnode_put(made(sub, name, VREG));
	}
	while (!end) {
		int n = entries(sub, &position, 512, seen, &end);

		CHECK(n >= 0, "read: %d", n);
		if (n <= 0) {
			break;
		}
		for (int i = 0; i < 64; i += 2) {
			snprintf(name, sizeof(name), "%d", i);
			if (seen[i] != 0 && there(sub, name)) {
				CHECK(removed(sub, name) == 0, "%s removed", name);
			}
		}
	}
	for (int i = 0; i < 64; i++) {
		CHECK(seen[i] == 1, "%d seen %u times", i, seen[i]);
	}
	position = 0;
	CHECK(entries(sub, &position, 8, NULL, &end) == -EINVAL, "into a buffer no entry fits in");
	vnode_put(a);
	vnode_put(b);
	vnode_put(sub);
	vnode_put(dir);
	remounted();
	CHECK(there(root, "b") && there(root, "moved") && there(root, "link"), "mounted again");
	dir = found(root, "dir");
	sub = found(dir, "sub");
	CHECK(there(sub, "also") && there(sub, "1") && !there(sub, "2"), "below too");
	vnode_put(sub);
	vnode_put(dir);
	unmounted();
}

/* a file removed, or renamed over, while it is open stays until it is closed; a crash meanwhile leaves nothing of it */
static void
open_files(void)
{
	uint8_t *data = bytes(4 << 20, 4);
	uint64_t before;
	vnode_t vp, over;

	mounted();
	CHECK(rw_commit(rm, true) == 0, "committed");
	before = free_blocks();
	vp = made(root, "open", VREG);
	CHECK(wrote(vp, 0, data, 4 << 20, 0) == 4 << 20 && removed(root, "open") == 0 && !there(root, "open"), "removed");
	holds(vp, 0, data, 4 << 20, "open still");
	CHECK(rw_commit(rm, true) == 0, "committed");
	holds(vp, 0, data, 4 << 20, "open still, committed");
	CHECK(before - free_blocks() >= 1024, "its blocks kept: %llu", before - free_blocks());
	vnode_put(vp);
	CHECK(rw_commit(rm, true) == 0, "committed");
	CHECK(before - free_blocks() < 32, "its blocks given back: %llu short", before - free_blocks());
	/* renamed over */
	over = made(root, "over", VREG);
	CHECK(wrote(over, 0, data, 4 << 20, 0) == 4 << 20, "written");
	vnode_put(made(root, "new", VREG));
	CHECK(renamed(root, "new", root, "over", 0) == 0, "renamed over");
	holds(over, 0, data, 4 << 20, "renamed over, open still");
	CHECK(rw_commit(rm, true) == 0, "committed");
	crashed(1);
	CHECK(rm->rm_purged == 1, "%llu orphans purged by the mount", rm->rm_purged);
	CHECK(rw_commit(rm, true) == 0, "committed");
	CHECK(before - free_blocks() < 32, "after a crash its blocks given back: %llu short", before - free_blocks());
	unmounted();
}

static void
attributed(void)
{
	static const size_t of[] = { 0, 1, 3804, 3805, 32768, 40000, 1 << 20 };
	uint8_t *data = bytes((1 << 20) + 16, 5), *back = malloc((1 << 20) + 1);
	char name[128];
	long n;
	vnode_t vp;

	mounted();
	vp = made(root, "file", VREG);
	for (int pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < sizeof(of) / sizeof(of[0]); i++) {
			snprintf(name, sizeof(name), "size.%zu", of[i]);
			CHECK(pass != 0 || set_attribute(vp, name, data + i, of[i], 0) == 0, "%s set", name);
			CHECK(attribute(vp, name, NULL, 0) == (long)of[i], "%s: %ld bytes", name, attribute(vp, name, NULL, 0));
			n = attribute(vp, name, back, (1 << 20) + 1);
			CHECK(n == (long)of[i] && memcmp(back, data + i, of[i]) == 0, "%s read: %ld", name, n);
		}
		vnode_put(vp);
		remounted();
		vp = found(root, "file");
	}
	CHECK(set_attribute(vp, "size.1", "x", 1, XATTR_CREATE) == EEXIST && set_attribute(vp, "none", "x", 1, XATTR_REPLACE) == ENOATTR, "made, replaced");
	CHECK(attribute(vp, "size.32768", back, 100) == -ERANGE, "too small a buffer");
	CHECK(no_attribute(vp, "size.1048576") == 0 && no_attribute(vp, "size.1048576") == ENOATTR, "removed");
	/* names enough for more than one 32 KB piece of memory */
	for (int i = 0; i < 700; i++) {
		snprintf(name, sizeof(name), "%0100d", i);
		CHECK(set_attribute(vp, name, "x", 1, 0) == 0, "%d of many", i);
	}
	n = attributes(vp, NULL, 0);
	CHECK(n > 700 * 101 && attributes(vp, (char *)back, 1 << 20) == n, "listed: %ld bytes", n);
	vnode_put(vp);
	unmounted();
}

static void
clones(void)
{
	uint8_t *data = bytes(100000, 6), back[8];
	char name[200];
	vnode_t vp, copy, dir, sub, far;

	mounted();
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 0, data, 50000, 0) == 50000 && cut(vp, 200000) == 0 && wrote(vp, 200000, data, 100000, 0) == 100000, "written");
	CHECK(set_attribute(vp, "small", "s", 1, 0) == 0 && set_attribute(vp, "large", data, 90000, 0) == 0, "attributes");
	CHECK(cloned(vp, root, "copy", &copy) == 0, "cloned");
	CHECK(told(copy).va_data_size == 300000 && attribute(copy, "large", NULL, 0) == 90000, "its size and attributes");
	CHECK(wrote(vp, 0, "changed", 7, 0) == 7, "the first changed");
	holds(copy, 0, data, 50000, "the clone");
	holds(copy, 200000, data, 100000, "the clone's end");
	vnode_put(copy);
	/* a directory with more names than 32 KB hold, and directories in it */
	dir = made(root, "dir", VDIR);
	for (int i = 0; i < 600; i++) {
		snprintf(name, sizeof(name), "%0120d", i);
		sub = made(dir, name, VREG);
		CHECK(wrote(sub, 0, &i, sizeof(i), 0) == sizeof(i), "written");
		vnode_put(sub);
	}
	sub = made(dir, "sub", VDIR);
	vnode_put(made(sub, "link", VLNK));
	CHECK(cloned(vp, sub, "deep", &far) == 0, "a file into it");
	vnode_put(far);
	CHECK(cloned(dir, sub, "itself", &copy) == EINVAL && cloned(dir, dir, "itself", &copy) == EINVAL, "into itself");
	CHECK(cloned(dir, root, "dir2", &copy) == 0, "a directory cloned");
	vnode_put(sub);
	vnode_put(dir);
	vnode_put(vp);
	if (copy != NULLVP) {
		vnode_put(copy);
	}
	remounted();
	dir = found(root, "dir2");
	for (int i = 0; i < 600; i++) {
		int is = -1;

		snprintf(name, sizeof(name), "%0120d", i);
		vp = found(dir, name);
		CHECK(got(vp, 0, back, 8) == sizeof(is) && (memcpy(&is, back, sizeof(is)), is) == i, "%d holds %d", i, is);
		vnode_put(vp);
	}
	sub = found(dir, "sub");
	vp = found(sub, "deep");
	CHECK(there(sub, "link") && told(vp).va_data_size == 300000, "below it");
	vnode_put(vp);
	vnode_put(sub);
	vnode_put(dir);
	unmounted();
}

/* a volume that fills: a write is refused, not lost; and removing makes room again */
static void
full(void)
{
	uint8_t *data = bytes(1 << 20, 7);
	uint64_t at = 0;
	int files = 0;
	long n = 0;
	char name[32];
	vnode_t vp;

	mounted();
	for (; files < 200; files++) {
		snprintf(name, sizeof(name), "%d", files);
		vp = NULLVP;
		if (VNOP(root, create, .a_dvp = root, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_context = &as_root) != 0) {
			break;
		}
		n = wrote(vp, 0, data, 1 << 20, 0);
		vnode_put(vp);
		if (n != 1 << 20) {
			break;
		}
		at += 1 << 20;
	}
	CHECK(n == -ENOSPC && at >= 48 << 20, "%ld after %llu bytes", n, at);
	CHECK(rw_commit(rm, true) == 0 && !rm->rm_broken, "committed, full");
	for (int i = 0; i < files; i++) {
		snprintf(name, sizeof(name), "%d", i);
		vp = found(root, name);
		vnode_put(vp);
		fake_evict(vp);
		vp = found(root, name);
		holds(vp, 0, data, 1 << 20, name);
		vnode_put(vp);
	}
	for (int i = 0; i < files; i += 2) {
		snprintf(name, sizeof(name), "%d", i);
		CHECK(removed(root, name) == 0, "%s removed from a full volume", name);
	}
	CHECK(rw_commit(rm, true) == 0, "committed");
	vp = made(root, "after", VREG);
	CHECK(wrote(vp, 0, data, 1 << 20, 0) == 1 << 20 && synced(vp) == 0, "written after");
	vnode_put(vp);
	unmounted();
}

/* writes of a few bytes, thousands of them into the same pages: they are no reason to call the volume full */
static void
small_writes(void)
{
	vnode_t vp;
	int n = 0;

	mounted();
	fake_current = as_user;
	vp = made(root, "log", VREG);
	while (n < 40000 && wrote(vp, 0, "0123456789", 10, IO_APPEND) == 10) {
		n++;
	}
	CHECK(n == 40000, "refused after %d bytes, with %llu blocks free", n * 10, free_blocks());
	CHECK(told(vp).va_data_size == (uint64_t)n * 10, "%llu bytes", told(vp).va_data_size);
	fake_current = as_root;
	vnode_put(vp);
	unmounted();
}

/* O_SYNC: a write is on the disk when it returns, its length too */
static void
synchronous(void)
{
	uint8_t *data = bytes(50000, 10);
	vnode_t vp;

	mounted();
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 0, data, 100, 0) == 100, "an ordinary write");
	CHECK(wrote(vp, 100, data + 100, 49900, IO_SYNC) == 49900, "one with O_SYNC: %ld", wrote(vp, 100, data + 100, 49900, IO_SYNC));
	crashed(2);
	vp = found(root, "file");
	CHECK(told(vp).va_data_size == 50000, "%llu bytes", told(vp).va_data_size);
	holds(vp, 0, data, 50000, "after the power was gone");
	vnode_put(vp);
	unmounted();
}

/* a file run as its owner is that no longer once anybody but the superuser has changed what is in it */
static void
set_user_id(void)
{
	struct vnode_attr va;
	vnode_t vp;

	mounted();
	vp = made(root, "tool", VREG);
	for (int i = 0; i < 4; i++) {
		VATTR_INIT(&va);
		VATTR_SET(&va, va_mode, 06755);
		CHECK(VNOP(vp, setattr, .a_vp = vp, .a_vap = &va, .a_context = &as_root) == 0 && told(vp).va_mode == 06755, "set");
		asking = i < 2 ? &as_root : &as_user;
		CHECK(i % 2 == 0 ? wrote(vp, 0, "changed", 7, 0) == 7 : cut(vp, 3) == 0, "changed");
		asking = &as_root;
		CHECK(told(vp).va_mode == (i < 2 ? 06755 : 0755), "%s by %s: %o", i % 2 == 0 ? "written" : "cut", i < 2 ? "root" : "a user", told(vp).va_mode);
	}
	vnode_put(vp);
	unmounted();
}

/* the disk stops taking writes: fsync says so, nothing more is written, and what was synced before is there */
static void
failing(void)
{
	uint8_t *data = bytes(200000, 8);

	for (unsigned turn = 2; turn <= 49; turn++) {
		const unsigned nth = turn / 2;
		vnode_t vp, other;
		uint64_t left;
		int first, second;

		mounted();
		vp = made(root, "kept", VREG);
		CHECK(wrote(vp, 0, data, 200000, 0) == 200000 && synced(vp) == 0, "kept");
		vnode_put(vp);
		other = made(root, "lost", VREG);
		disk.fail_write = nth;
		disk.fail_once = turn % 2 != 0;         /* (one write alone, or it and all after it) */
		first = wrote(other, 0, data, 200000, 0) == 200000 ? 0 : EIO;
		first = first != 0 ? first : synced(other);
		left = disk.fail_write;
		CHECK(left > 1 || first != 0, "write %u failed%s and fsync said 0", nth, disk.fail_once ? ", once," : "");
		if (!disk.fail_once && left == 1) {
			second = synced(other);
			CHECK(second != 0, "write %u failed and the second fsync said 0", nth);
		} else if (first != 0 && !rm->rm_broken) {
			first = synced(other);          /* (it took them this time) */
			CHECK(first == 0, "the second fsync: %d", first);
		}
		crashed(nth);
		vp = found(root, "kept");
		holds(vp, 0, data, 200000, "synced before");
		vnode_put(vp);
		if (first == 0) {
			vp = found(root, "lost");
			holds(vp, 0, data, 200000, "synced");
			vnode_put(vp);
		}
		unmounted();
		free(disk.data);
		free(disk.safe);
		free(disk.written);
	}
	mounted();
	unmounted();
}

/* the pageout daemon: it never waits for the mount's lock, and what it writes is what the file holds */
static void
paged_out(void)
{
	uint8_t *data = bytes(1 << 20, 9);
	vnode_t vp;

	mounted();
	vp = made(root, "file", VREG);
	CHECK(cut(vp, 1 << 20) == 0, "long, and empty");
	for (uint64_t at = 0; at < 1 << 20; at += PAGE_SIZE) {
		memcpy(fake_mapped(vp, at, true), data + at, PAGE_SIZE);
	}
	fake_privileged = true;
	lck_rw_lock_exclusive(&rm->rm_lock);
	(void)ubc_msync(vp, 0, 1 << 20, NULL, UBC_PUSHDIRTY);
	lck_rw_unlock_exclusive(&rm->rm_lock);
	CHECK(told(vp).va_data_alloc == 0, "nothing written while the lock is held: %llu", told(vp).va_data_alloc);
	(void)ubc_msync(vp, 0, 1 << 20, NULL, UBC_PUSHDIRTY);
	fake_privileged = false;
	CHECK(told(vp).va_data_alloc == 1 << 20, "%llu bytes written", told(vp).va_data_alloc);
	vnode_put(vp);
	fake_evict(vp);
	vp = found(root, "file");
	holds(vp, 0, data, 1 << 20, "from the disk");
	vnode_put(vp);
	unmounted();
}

/* ---- anything, beside a plain copy ---- */

#define MODELS          24
#define MODEL_MAX       (400 << 10)
static struct model {
	bool there, kept;               /* kept: as it is now, it was there at a commit, and nothing was done to it since */
	size_t size;
	uint8_t *data;
} models[MODELS];

static uint32_t random_state = 1;

static uint32_t
chance(uint32_t below)
{
	random_state = random_state * 1664525u + 1013904223u;
	return (random_state >> 8) % below;
}

static const char *
model_name(int i)
{
	static char name[4][16];
	static unsigned turn;

	turn = (turn + 1) % 4;
	snprintf(name[turn], sizeof(name[turn]), "file%d", i);
	return name[turn];
}

static void
models_checked(const char *when, bool only_kept)
{
	for (int i = 0; i < MODELS; i++) {
		if (only_kept && !models[i].kept) {
			continue;
		}
		CHECK(there(root, model_name(i)) == models[i].there, "%s: file %d %s", when, i, models[i].there ? "is not there" : "is there");
		if (models[i].there && there(root, model_name(i))) {
			vnode_t vp = found(root, model_name(i));

			CHECK(told(vp).va_data_size == models[i].size, "%s: file %d has %llu bytes, not %zu", when, i, told(vp).va_data_size, models[i].size);
			if (told(vp).va_data_size == models[i].size) {
				holds(vp, 0, models[i].data, models[i].size, when);
			}
			vnode_put(vp);
		}
	}
}

static void
step(void)
{
	const int i = (int)chance(MODELS), j = (int)chance(MODELS);
	struct model *m = &models[i], *o = &models[j];
	vnode_t vp, copy;

	if (!m->there) {
		vnode_put(made(root, model_name(i), VREG));
		*m = (struct model){ .there = true, .data = m->data };
		return;
	}
	vp = found(root, model_name(i));
	switch (chance(12)) {
	case 0: case 1: case 2: case 3: {
		const size_t at = chance(4) == 0 ? chance(MODEL_MAX / 2) : chance((uint32_t)m->size + 1), size = 1 + chance(chance(3) == 0 ? MODEL_MAX / 2 : 9000);
		uint8_t *data = bytes(size, chance(1000));

		CHECK(wrote(vp, at, data, size, 0) == (long)size, "written");
		if (at > m->size) {
			memset(m->data + m->size, 0, at - m->size);
		}
		memcpy(m->data + at, data, size);
		m->size = MAX(m->size, at + size);
		m->kept = false;
		free(data);
		break;
	}
	case 4: case 5: {
		const size_t size = chance(MODEL_MAX);

		CHECK(cut(vp, size) == 0, "cut");
		if (size > m->size) {
			memset(m->data + m->size, 0, size - m->size);
		}
		m->size = size;
		m->kept = false;
		break;
	}
	case 6:
		CHECK(removed(root, model_name(i)) == 0, "removed");
		m->there = m->kept = false;
		break;
	case 7:
		if (i != j) {
			uint8_t *data = o->data;

			CHECK(renamed(root, model_name(i), root, model_name(j), 0) == 0, "renamed");
			*o = *m;
			o->kept = m->kept = m->there = false;
			m->data = data;
		}
		break;
	case 8:
		if (!o->there) {
			CHECK(cloned(vp, root, model_name(j), &copy) == 0, "cloned");
			vnode_put(copy);
			memcpy(o->data, m->data, m->size);
			o->size = m->size;
			o->there = true;
			o->kept = false;
		}
		break;
	case 9:
		vnode_put(vp);
		fake_evict(vp);
		return;
	case 10:
		if (m->size != 0) {
			const size_t at = chance((uint32_t)m->size);

			fake_mapped(vp, at & ~(size_t)PAGE_MASK, true)[at & PAGE_MASK] = m->data[at] = (uint8_t)chance(256);
			m->kept = false;
		}
		break;
	case 11:
		holds(vp, 0, m->data, m->size, "read");
		break;
	}
	vnode_put(vp);
}

static void
models_made(void)
{
	for (int i = 0; i < MODELS; i++) {
		models[i] = (struct model){ .data = calloc(1, MODEL_MAX * 2) };
	}
}

static void
anything(void)
{
	mounted();
	models_made();
	for (int n = 0; n < 12000 && failures < 5; n++) {
		step();
		fake_push_early = chance(4) == 0;
		if (chance(300) == 0) {
			CHECK(rw_commit(rm, chance(2) == 0) == 0, "committed");
		}
		if (chance(1500) == 0) {
			remounted();
			models_checked("mounted again", false);
		}
	}
	models_checked("at the end", false);
	unmounted();
}

/*
 * The power gone anywhere: every file committed (its pages first) and not touched since is as it was, however much was
 * done to the others -- blocks given back but not committed so are nobody's yet.
 */
static void
power(void)
{
	mounted();
	models_made();
	for (unsigned round = 1; round <= 60 && failures < 5; round++) {
		const uint32_t steps = 1 + chance(120);
		vnode_t vp;

		CHECK(rw_commit(rm, true) == 0, "committed");
		for (int i = 0; i < MODELS; i++) {
			models[i].kept = true;
		}
		for (uint32_t n = 0; n < steps; n++) {
			step();
			fake_push_early = chance(3) == 0;
			if (chance(60) == 0) {
				CHECK(rw_commit(rm, false) == 0, "committed");
			}
		}
		if (chance(2) == 0) {
			disk.fail_write = 1 + chance(12);       /* (gone in the middle of a commit) */
			(void)rw_commit(rm, true);
		}
		crashed(round);
		models_checked("after the power was gone", true);
		/* what became of the others is not known: whatever is there now is taken for them */
		for (int i = 0; i < MODELS && failures == 0; i++) {
			struct model *m = &models[i];

			if ((m->there = look(root, model_name(i), &vp) == 0)) {
				m->size = told(vp).va_data_size;
				CHECK(m->size <= 2 * MODEL_MAX && got(vp, 0, m->data, m->size) == (long)m->size, "file %d read", i);
				vnode_put(vp);
			}
		}
	}
	unmounted();
}

static void
into_a_mapping(void)
{
	uint8_t *data = bytes(20000, 3);
	vnode_t buffer, file, link;

	mounted();
	buffer = made(root, "mapped", VREG);
	file = made(root, "file", VREG);
	link = made(root, "link", VLNK);
	CHECK(wrote(buffer, 0, data, 20000, 0) == 20000 && wrote(file, 0, data, 20000, 0) == 20000, "written");
	CHECK(set_attribute(file, "one", "1", 1, 0) == 0, "its attribute");
	CHECK(synced(buffer) == 0, "on the disk");
	copied_into(buffer, root, file, link);
	vnode_put(buffer);
	vnode_put(file);
	vnode_put(link);
	unmounted();
	free(data);
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
	{ "files", files }, { "holes", holes }, { "sizes", sizes }, { "names", names }, { "open_files", open_files },
	{ "attributed", attributed }, { "clones", clones }, { "full", full }, { "small_writes", small_writes },
	{ "synchronous", synchronous }, { "set_user_id", set_user_id }, { "failing", failing }, { "paged_out", paged_out },
	{ "anything", anything }, { "power", power }, { "into_a_mapping", into_a_mapping },
};

static bool
whole_file(const char *path, const char *mode, uint8_t **data, size_t *size)
{
	FILE *file = fopen(path, mode);
	bool done;

	if (file == NULL) {
		return false;
	}
	if (mode[0] == 'w') {
		done = fwrite(*data, 1, *size, file) == *size;
	} else {
		fseek(file, 0, SEEK_END);
		*size = (size_t)ftell(file);
		rewind(file);
		*data = malloc(*size);
		done = fread(*data, 1, *size, file) == *size;
	}
	return fclose(file) == 0 && done;
}

int
main(int argc, char **argv)
{
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (argc >= 3 && strcmp(argv[1], scenarios[i].name) == 0) {
			if (!whole_file(argv[2], "rb", &image, &image_size)) {
				fprintf(stderr, "%s: not read\n", argv[2]);
				return 1;
			}
			scenarios[i].run();
			if (argc >= 4 && !whole_file(argv[3], "wb", &disk.data, &image_size)) {
				fprintf(stderr, "%s: not written\n", argv[3]);
				return 1;
			}
			printf("%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}

/*
 * The file system in memory (fs/ramfs), which /private/var and /tmp are kept in, against the kernel's file system layer
 * of workbench/fakevfs: files and their holes, mappings, sizes, names, directories read while they change, extended
 * attributes, clones, and what all of it is charged to the mount's room. After every scenario what is charged is counted
 * again from the nodes themselves (audit), the volume is unmounted, and every byte must have been given back.
 *
 *   ramfs_test             the scenarios' names
 *   ramfs_test NAME        one of them
 */
#include "fakevfs/vfs.h"
#include "miscfs/ramfs/ramfs.c"
#include "miscfs/ramfs/ramfs_vnops.c"
#include "miscfs/ramfs/ramfs_xattr.c"
#include "miscfs/ramfs/ramfs_clone.c"
#include "miscfs/ramfs/ramfs_vfsops.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct fake_mount volume;
static struct ramfs_mount *rm;
static vnode_t root;
static struct fake_vfs_context as_root = { 0 }, as_user = { 501 };

/* ---- the calls a program makes, as VFS makes them of the file system ---- */

static struct componentname *
called(struct componentname *cn, const char *name, uint32_t operation)
{
	*cn = (struct componentname){ .cn_nameiop = operation, .cn_flags = ISLASTCN | (strcmp(name, "..") == 0 ? ISDOTDOT : 0),
		.cn_pnbuf = (char *)(uintptr_t)name, .cn_pnlen = (int)strlen(name) + 1, .cn_nameptr = (char *)(uintptr_t)name,
		.cn_namelen = (int)strlen(name) };
	return cn;
}
#define NAME(name, operation) called(&(struct componentname){ 0 }, (name), (operation))

static int
look(vnode_t dir, const char *name, vnode_t *vpp)
{
	return VNOP(dir, lookup, .a_dvp = dir, .a_vpp = vpp, .a_cnp = NAME(name, LOOKUP), .a_context = &as_root);
}

static bool
there(vnode_t dir, const char *name)
{
	vnode_t vp;
	int error = look(dir, name, &vp);

	if (error == 0) {
		vnode_put(vp);
	}
	return error == 0;
}

static vnode_t
made(vnode_t dir, const char *name, enum vtype type)
{
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	int error;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0755);
	if (type == VDIR) {
		error = VNOP(dir, mkdir, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = &as_root);
	} else if (type == VLNK) {
		error = VNOP(dir, symlink, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va,
		    .a_target = (char *)(uintptr_t)"where/it/points", .a_context = &as_root);
	} else {
		error = VNOP(dir, create, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = &as_root);
	}
	CHECK(error == 0, "%s made: %d", name, error);
	return vp;
}

/* bytes moved, or an errno negated */
static long
wrote(vnode_t vp, uint64_t offset, const void *data, size_t size, int flags)
{
	struct uio uio = { .base = (char *)(uintptr_t)data, .resid = size, .to_kernel = true, .offset = (off_t)offset };
	int error = VNOP(vp, write, .a_vp = vp, .a_uio = &uio, .a_ioflag = flags, .a_context = &as_root);

	return error ? -error : (long)(size - uio.resid);
}

static long
got(vnode_t vp, uint64_t offset, void *data, size_t size)
{
	struct uio uio = { .base = data, .resid = size, .offset = (off_t)offset };
	int error = VNOP(vp, read, .a_vp = vp, .a_uio = &uio, .a_context = &as_root);

	return error ? -error : (long)(size - uio.resid);
}

static int
cut(vnode_t vp, uint64_t size)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_data_size, size);
	return VNOP(vp, setattr, .a_vp = vp, .a_vap = &va, .a_context = &as_root);
}

static struct vnode_attr
told(vnode_t vp)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	CHECK(VNOP(vp, getattr, .a_vp = vp, .a_vap = &va, .a_context = &as_root) == 0, "attributes");
	return va;
}

static int
removed(vnode_t dir, const char *name)
{
	vnode_t vp;
	int error = look(dir, name, &vp);

	if (error == 0) {
		error = vnode_vtype(vp) == VDIR ?
		    VNOP(dir, rmdir, .a_dvp = dir, .a_vp = vp, .a_cnp = NAME(name, DELETE), .a_context = &as_root) :
		    VNOP(dir, remove, .a_dvp = dir, .a_vp = vp, .a_cnp = NAME(name, DELETE), .a_context = &as_root);
		vnode_put(vp);
	}
	return error;
}

/* FLAGS: VFS_RENAME_SWAP, VFS_RENAME_EXCL, 0 */
static int
renamed(vnode_t fdir, const char *from, vnode_t tdir, const char *to, int flags)
{
	vnode_t fvp, tvp = NULLVP;
	int error = look(fdir, from, &fvp);

	if (error) {
		return error;
	}
	(void)look(tdir, to, &tvp);
	error = flags ? VNOP(fvp, renamex, .a_fdvp = fdir, .a_fvp = fvp, .a_fcnp = NAME(from, DELETE), .a_tdvp = tdir, .a_tvp = tvp,
		.a_tcnp = NAME(to, RENAME), .a_flags = flags, .a_context = &as_root) :
	    VNOP(fvp, rename, .a_fdvp = fdir, .a_fvp = fvp, .a_fcnp = NAME(from, DELETE), .a_tdvp = tdir, .a_tvp = tvp,
		.a_tcnp = NAME(to, RENAME), .a_context = &as_root);
	vnode_put(fvp);
	if (tvp != NULLVP) {
		vnode_put(tvp);
	}
	return error;
}

static int
set_attribute(vnode_t vp, const char *name, const void *data, size_t size, int options)
{
	struct uio uio = { .base = (char *)(uintptr_t)data, .resid = size, .to_kernel = true };

	return VNOP(vp, setxattr, .a_vp = vp, .a_name = name, .a_uio = &uio, .a_options = options, .a_context = &as_root);
}

/* bytes, or an errno negated */
static long
attribute(vnode_t vp, const char *name, void *data, size_t room)
{
	struct uio uio = { .base = data, .resid = room };
	size_t size = 0;
	int error = VNOP(vp, getxattr, .a_vp = vp, .a_name = name, .a_uio = data != NULL ? &uio : NULL, .a_size = &size, .a_context = &as_root);

	return error ? -error : data != NULL ? (long)(room - uio.resid) : (long)size;
}

static long
attributes(vnode_t vp, char *names, size_t room)
{
	struct uio uio = { .base = names, .resid = room };
	size_t size = 0;
	int error = VNOP(vp, listxattr, .a_vp = vp, .a_uio = names != NULL ? &uio : NULL, .a_size = &size, .a_context = &as_root);

	return error ? -error : names != NULL ? (long)(room - uio.resid) : (long)size;
}

static int
no_attribute(vnode_t vp, const char *name)
{
	return VNOP(vp, removexattr, .a_vp = vp, .a_name = name, .a_context = &as_root);
}

static int
cloned(vnode_t from, vnode_t dir, const char *name, vnode_t *vpp)
{
	struct vnode_attr va;

	*vpp = NULLVP;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0755);
	return VNOP(from, clonefile, .a_fvp = from, .a_dvp = dir, .a_vpp = vpp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = &as_root);
}

/* the names a read of the directory gives from *POSITION on, each counted into SEEN (names of digits); entries, or -errno */
static int
entries(vnode_t dir, off_t *position, size_t room, unsigned *seen, bool *end)
{
	char buffer[PAGE_SIZE] __attribute__((aligned(8)));
	struct uio uio = { .base = buffer, .resid = room, .offset = *position };
	int eof = 0, count = 0, error;
	size_t at = 0;

	error = VNOP(dir, readdir, .a_vp = dir, .a_uio = &uio, .a_eofflag = &eof, .a_numdirent = &count, .a_context = &as_root);
	if (error) {
		return -error;
	}
	for (int i = 0; i < count; i++) {
		struct dirent *d = (struct dirent *)(void *)(buffer + at);

		CHECK(d->d_reclen != 0 && (d->d_reclen & 3) == 0 && strlen(d->d_name) == d->d_namlen, "entry %d of %d bytes", i, d->d_reclen);
		if (d->d_name[0] >= '0' && d->d_name[0] <= '9' && seen != NULL) {
			seen[atoi(d->d_name)]++;
		}
		at += d->d_reclen;
	}
	CHECK(at == room - uio.resid, "%zu bytes of entries in %zu", at, room - uio.resid);
	*position = uio.offset;
	*end = eof != 0;
	return count;
}

/* ---- the volume ---- */

static size_t memory_before;

static void
mounted(uint64_t pages)
{
	static bool started;

	if (!started) {
		fake_vfs_start(&ramfs_vnodeop_opv_desc);
		started = true;
	}
	memory_before = fake_memory;
	volume = (struct fake_mount){ .mnt_op = &ramfs_vfsops };
	CHECK(ramfs_vfsops.vfs_mount(&volume, NULLVP, 0, &as_root) == 0, "mounted");
	rm = RAMFS_MP(&volume);
	if (pages != 0) {
		rm->rm_max_pages = pages;
	}
	fake_no_waiting[0] = &rm->rm_lock;
	fake_no_waiting[1] = &ramfs_slab_lock;
	CHECK(ramfs_vfsops.vfs_root(&volume, &root, &as_root) == 0, "its root");
}

/* what the mount says is in use, against what its nodes hold */
static void
audit(const char *when)
{
	uint64_t pages = 0, slots = 0, nodes = 0, held = 0;

	for (unsigned i = 0; i < RAMFS_HASH_SIZE; i++) {
		for (struct ramfs_node *node = rm->rm_hash[i]; node != NULL; node = node->rn_hnext) {
			struct ramfs_xattr *xa;
			size_t bytes = 0;
			uint64_t here = 0;

			nodes++;
			for (uint64_t slot = 0; slot < node->rn_nslots; slot++) {
				here += node->rn_pages[slot] != NULL;
			}
			CHECK(here == node->rn_nalloc, "%s: a node of %llu pages says %llu", when, here, node->rn_nalloc);
			TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
				bytes += xa->rx_namelen + xa->rx_size;
			}
			CHECK(bytes == node->rn_xattr_bytes, "%s: a node with %zu bytes of attributes says %zu", when, bytes, node->rn_xattr_bytes);
			held += here;
			pages += here + ramfs_xattr_pages(bytes);
			slots += node->rn_nslots * sizeof(void *);
		}
	}
	pages += ramfs_slot_pages(slots);
	CHECK(slots == rm->rm_slot_bytes, "%s: %llu bytes of tables, %llu said", when, slots, rm->rm_slot_bytes);
	CHECK(pages == rm->rm_pages, "%s: %llu pages in use, %llu said", when, pages, rm->rm_pages);
	CHECK(nodes == rm->rm_nodes, "%s: %llu nodes, %llu said", when, nodes, rm->rm_nodes);
	CHECK(held == ramfs_pages_in_use, "%s: %llu pages of files, %llu said", when, held, (uint64_t)ramfs_pages_in_use);
}

static void
unmounted(void)
{
	audit("at the end");
	vnode_put(root);
	CHECK(ramfs_vfsops.vfs_unmount(&volume, 0, &as_root) == 0, "unmounted");
	CHECK(fake_vnodes == 0, "%u vnodes left", fake_vnodes);
	CHECK(ramfs_pages_in_use == 0 && ramfs_nslabs == 0 && ramfs_slab_bytes == 0, "%llu pages and %u slabs left",
	    (uint64_t)ramfs_pages_in_use, ramfs_nslabs);
	CHECK(fake_memory == memory_before + ramfs_slabs_room * sizeof(*ramfs_slabs), "%zu bytes not given back",
	    fake_memory - memory_before - ramfs_slabs_room * sizeof(*ramfs_slabs));
}

static uint8_t *
bytes(size_t size, unsigned seed)
{
	uint8_t *data = malloc(size);

	for (size_t i = 0; i < size; i++) {
		data[i] = (uint8_t)(1 + (i * 31 + seed * 7 + (i >> 11)) % 255);         /* (never 0: a page of zeros is a hole) */
	}
	return data;
}

/* ---- the scenarios ---- */

static void
files(void)
{
	uint8_t *data = bytes(100000, 1), *back = calloc(1, 200000);
	vnode_t vp;

	mounted(0);
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 5000, data, 100000, 0) == 100000 && told(vp).va_data_size == 105000, "written");
	CHECK(got(vp, 0, back, 200000) == 105000 && memcmp(back + 5000, data, 100000) == 0 && back[0] == 0 && back[4999] == 0, "read back");
	CHECK(wrote(vp, 0, "end", 3, IO_APPEND) == 3 && got(vp, 105000, back, 10) == 3 && memcmp(back, "end", 3) == 0, "at the end");
	CHECK(got(vp, 105003, back, 10) == 0, "past the end");
	/* a hole costs nothing, and zeros written make one again */
	CHECK(wrote(vp, 40 * PAGE_SIZE, "x", 1, 0) == 1 && told(vp).va_data_alloc == 8 * PAGE_SIZE, "%llu", told(vp).va_data_alloc);
	memset(back, 0, 200000);
	CHECK(wrote(vp, PAGE_SIZE, back, 2 * PAGE_SIZE, 0) == 2 * PAGE_SIZE && told(vp).va_data_alloc == 6 * PAGE_SIZE, "%llu", told(vp).va_data_alloc);
	CHECK(got(vp, PAGE_SIZE - 1, back, 2) == 2 && back[0] != 0 && back[1] == 0, "the hole's edge");
	CHECK(wrote(root, 0, "x", 1, 0) == -EISDIR && got(root, 0, back, 1) == -EISDIR, "a directory's");
	/* an address that is not the program's: said, and the file as it was */
	fake_uiomove_fault_at = fake_uiomove_calls + 1;
	CHECK(wrote(vp, 0, "y", 1, 0) == -EFAULT && got(vp, 5000, back, 1) == 1 && back[0] == data[0], "a bad address");
	/* written by somebody else than root: no longer set-user-ID */
	RAMFS_NODE(vp)->rn_mode = 04755;
	{
		struct uio uio = { .base = (char *)(uintptr_t)"z", .resid = 1, .to_kernel = true };

		CHECK(VNOP(vp, write, .a_vp = vp, .a_uio = &uio, .a_context = &as_user) == 0 && told(vp).va_mode == 0755, "%o", told(vp).va_mode);
	}
	vnode_put(vp);
	unmounted();
}

static void
sizes(void)
{
	uint8_t *data = bytes(10 * PAGE_SIZE, 2), *back = calloc(1, 10 * PAGE_SIZE);
	uint64_t before;
	vnode_t vp;

	mounted(20000);
	vp = made(root, "file", VREG);
	before = rm->rm_pages;
	CHECK(wrote(vp, 0, data, 10 * PAGE_SIZE, 0) == 10 * PAGE_SIZE, "written");
	/* cut in the middle of a page and grown again: what was behind the cut reads as zeros */
	CHECK(cut(vp, 3 * PAGE_SIZE + 100) == 0 && told(vp).va_data_alloc == 4 * PAGE_SIZE && cut(vp, 10 * PAGE_SIZE) == 0, "cut and grown");
	CHECK(got(vp, 0, back, 10 * PAGE_SIZE) == 10 * PAGE_SIZE && memcmp(back, data, 3 * PAGE_SIZE + 100) == 0, "what was kept");
	for (unsigned i = 3 * PAGE_SIZE + 100; i < 10 * PAGE_SIZE; i++) {
		if (back[i] != 0) {
			CHECK(back[i] == 0, "byte %u is %u", i, back[i]);
			break;
		}
	}
	audit("after a cut");
	/* 32 GB of hole: its table is charged, and given back with it */
	CHECK(cut(vp, 32ull << 30) == 0 && rm->rm_pages > before + 1000, "%llu pages", rm->rm_pages);
	audit("at 32 GB");
	CHECK(cut(vp, 0) == 0 && rm->rm_pages == before, "%llu pages, %llu before", rm->rm_pages, before);
	CHECK(cut(vp, RAMFS_MAX_FILE + 1) == EFBIG && cut(root, 0) == EISDIR, "too large");
	CHECK(cut(vp, RAMFS_MAX_FILE) == ENOSPC && told(vp).va_data_size == 0, "a table larger than the room");
	CHECK(wrote(vp, RAMFS_MAX_FILE, "x", 1, 0) == -EFBIG, "written too far");
	/* no memory for a table: said, and the file as it was */
	fake_refuse_waiting = 1;
	CHECK(cut(vp, 1u << 30) == ENOMEM && told(vp).va_data_size == 0, "no memory");
	vnode_put(vp);
	unmounted();
}

/* the room run out in the middle of a write, and given back */
static void
full(void)
{
	uint8_t *data = bytes(64 * PAGE_SIZE, 3), *back = calloc(1, 64 * PAGE_SIZE);
	uint64_t before;
	vnode_t vp, other;
	long written;

	mounted(40);
	vp = made(root, "file", VREG);
	other = made(root, "other", VREG);
	before = rm->rm_pages;
	written = wrote(vp, 0, data, 64 * PAGE_SIZE, 0);
	CHECK(written == 39 * PAGE_SIZE && told(vp).va_data_size == (uint64_t)written, "%ld bytes of 64 pages in 40", written);
	CHECK(got(vp, 0, back, 64 * PAGE_SIZE) == written && memcmp(back, data, (size_t)written) == 0, "what was written");
	CHECK(wrote(vp, (uint64_t)written, data, 1, 0) == -ENOSPC && wrote(other, 0, data, 1, 0) == -ENOSPC, "no more");
	CHECK(wrote(vp, 100, "again", 5, 0) == 5, "a page there is may be written");
	CHECK(set_attribute(other, "user.name", "value", 5, 0) == ENOSPC, "an attribute");
	audit("full");
	vnode_put(vp);
	/* (one page is left charged: the table the other file was given before its write was refused) */
	CHECK(removed(root, "file") == 0 && rm->rm_pages == before + 1, "%llu pages, %llu before", rm->rm_pages, before);
	CHECK(wrote(other, 0, data, 1, 0) == 1, "room again");
	vnode_put(other);
	unmounted();
}

static void
mappings(void)
{
	uint8_t *data = bytes(3 * PAGE_SIZE, 4), *back = calloc(1, 3 * PAGE_SIZE), *seen;
	vnode_t vp;

	mounted(0);
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 0, data, 2 * PAGE_SIZE + 100, 0) == 2 * PAGE_SIZE + 100, "written");
	seen = fake_mapped(vp, PAGE_SIZE + 5, false);
	CHECK(seen != NULL && *seen == data[PAGE_SIZE + 5], "seen through a mapping");
	/* a write() is seen through a mapping that had the page already */
	CHECK(wrote(vp, PAGE_SIZE + 4, "\1\2\3", 3, 0) == 3 && *seen == 2, "%u", *seen);
	/* and what a mapping changes, by read() */
	CHECK(VNOP(vp, mmap, .a_vp = vp, .a_fflags = VM_PROT_WRITE, .a_context = &as_root) == 0, "mapped writable");
	*fake_mapped(vp, 7, true) = 77;
	CHECK(got(vp, 7, back, 1) == 1 && back[0] == 77, "%u", back[0]);
	/* the last page behind the end reads as zeros, and what a mapping left there is not in the file once it grows */
	seen = fake_mapped(vp, 2 * PAGE_SIZE + 100, true);
	CHECK(seen != NULL && *seen == 0, "behind the end");
	*seen = 99;
	CHECK(cut(vp, 3 * PAGE_SIZE) == 0 && got(vp, 2 * PAGE_SIZE + 100, back, 1) == 1 && back[0] == 0, "%u behind the old end", back[0]);
	CHECK(fake_mapped(vp, 3 * PAGE_SIZE, false) == NULL, "a page past the end");
	/* the pageout daemon does not wait for the mount: the page stays dirty, and is written another time */
	*fake_mapped(vp, 9, true) = 55;
	fake_privileged = true;
	lck_mtx_lock(&rm->rm_lock);
	CHECK(ubc_msync(vp, 0, PAGE_SIZE, NULL, UBC_PUSHDIRTY) == EAGAIN, "waited");
	lck_mtx_unlock(&rm->rm_lock);
	fake_privileged = false;
	CHECK(got(vp, 9, back, 1) == 1 && back[0] == 55, "%u", back[0]);
	/* a hole written to through a mapping, with nothing in the slabs that waits */
	CHECK(cut(vp, 200 * PAGE_SIZE) == 0, "grown");
	for (unsigned i = 10; i < 200; i++) {
		*fake_mapped(vp, i * PAGE_SIZE, true) = (uint8_t)i;
	}
	CHECK(ubc_msync(vp, 0, 200 * PAGE_SIZE, NULL, UBC_PUSHDIRTY) == 0 && got(vp, 150 * PAGE_SIZE, back, 1) == 1 && back[0] == 150, "paged out");
	vnode_put(vp);
	unmounted();
}

static void
names(void)
{
	vnode_t a, b, vp, up;
	uint64_t number;

	mounted(0);
	a = made(root, "a", VDIR);
	b = made(root, "b", VDIR);
	vp = made(a, "file", VREG);
	number = told(vp).va_fileid;
	CHECK(told(root).va_nlink == 4 && told(a).va_nlink == 2, "%llu links", told(root).va_nlink);
	{
		vnode_t none;

		CHECK(VNOP(a, lookup, .a_dvp = a, .a_vpp = &none, .a_cnp = NAME("new", CREATE)) == EJUSTRETURN, "a name to be made");
		CHECK(look(a, "new", &none) == ENOENT && look(vp, "new", &none) == ENOTDIR, "no such name");
		CHECK(VNOP(a, create, .a_dvp = a, .a_vpp = &none, .a_cnp = NAME("file", CREATE)) == EEXIST, "made twice");
		CHECK(VNOP(vp, link, .a_vp = vp, .a_tdvp = b, .a_cnp = NAME("second", CREATE)) == 0 && told(vp).va_nlink == 2, "linked");
		CHECK(VNOP(vp, link, .a_vp = vp, .a_tdvp = b, .a_cnp = NAME("second", CREATE)) == EEXIST, "linked twice");
		CHECK(VNOP(a, link, .a_vp = a, .a_tdvp = b, .a_cnp = NAME("dir", CREATE)) == EPERM, "a directory linked");
	}
	CHECK(renamed(a, "file", b, "second", 0) == 0 && there(a, "file") && there(b, "second"), "two names of one file: nothing is done");
	CHECK(removed(b, "second") == 0 && told(vp).va_nlink == 1, "one of them removed");
	CHECK(removed(root, "a") == ENOTEMPTY && renamed(root, "b", root, "a", 0) == ENOTEMPTY, "a directory with something in it");
	CHECK(renamed(root, "a", a, "inside", 0) == EINVAL, "into itself");
	/* a directory moved: its links and its .. */
	CHECK(renamed(root, "a", b, "moved", 0) == 0 && !there(root, "a") && there(b, "moved"), "moved");
	CHECK(told(root).va_nlink == 3 && told(b).va_nlink == 3, "%llu and %llu links", told(root).va_nlink, told(b).va_nlink);
	CHECK(look(a, "..", &up) == 0 && up == b, "its ..");
	vnode_put(up);
	{
		struct vnode_attr va;
		char name[MAXPATHLEN] = "";

		VATTR_INIT(&va);
		va.va_name = name;
		VATTR_WANTED(&va, va_name);
		CHECK(VNOP(a, getattr, .a_vp = a, .a_vap = &va) == 0 && strcmp(name, "moved") == 0, "its name is %s", name);
	}
	/* over a file, a directory */
	vnode_put(made(root, "file", VREG));
	CHECK(renamed(root, "file", b, "moved", 0) == EISDIR && renamed(b, "moved", root, "file", 0) == ENOTDIR, "of another kind");
	CHECK(renamed(a, "file", root, "file", VFS_RENAME_EXCL) == EEXIST, "over what is there");
	CHECK(renamed(a, "file", root, "file", VFS_RENAME_SWAP) == 0 && told(vp).va_fileid == number, "exchanged");
	{
		vnode_t now;

		CHECK(look(root, "file", &now) == 0 && now == vp, "the other name");
		vnode_put(now);
	}
	CHECK(renamed(b, "moved", root, "file", VFS_RENAME_SWAP) == 0 && told(root).va_nlink == 4 && told(b).va_nlink == 2, "a file and a directory");
	CHECK(look(a, "..", &up) == 0 && up == root, "its .. after that");
	vnode_put(up);
	{
		struct vnode_attr va;
		char name[MAXPATHLEN] = "";

		VATTR_INIT(&va);
		va.va_name = name;
		VATTR_WANTED(&va, va_name);
		CHECK(VNOP(a, getattr, .a_vp = a, .a_vap = &va) == 0 && strcmp(name, "file") == 0, "its name is %s", name);
	}
	CHECK(removed(root, "file") == ENOTEMPTY && removed(a, "file") == 0 && removed(root, "file") == 0, "all removed");
	CHECK(VNOP(a, create, .a_dvp = a, .a_vpp = &up, .a_cnp = NAME("late", CREATE)) == ENOENT, "made in a directory that is gone");
	vnode_put(a);
	vnode_put(b);
	vnode_put(vp);
	unmounted();
}

/* a file outlives its name while it is open, and its vnode while it has a name */
static void
lives(void)
{
	uint8_t back[4];
	vnode_t vp, again;
	uint64_t number, nodes;

	mounted(0);
	nodes = rm->rm_nodes;
	vp = made(root, "file", VREG);
	number = told(vp).va_fileid;
	CHECK(wrote(vp, 0, "text", 4, 0) == 4, "written");
	vnode_put(vp);
	fake_evict(vp);
	CHECK(look(root, "file", &again) == 0 && again != vp && told(again).va_fileid == number && got(again, 0, back, 4) == 4 &&
	    memcmp(back, "text", 4) == 0, "found again");
	vnode_put(again);
	CHECK(ramfs_vfsops.vfs_vget(&volume, number, &vp, &as_root) == 0 && vp == again, "by its number");
	CHECK(removed(root, "file") == 0 && got(vp, 0, back, 4) == 4 && told(vp).va_nlink == 0, "open without a name");
	CHECK(ramfs_vfsops.vfs_vget(&volume, number, &again, &as_root) == ENOENT, "without a name by its number");
	vnode_put(vp);
	CHECK(rm->rm_nodes == nodes, "%llu nodes", rm->rm_nodes);
	/* no vnode to be had: nothing is left of the name */
	fake_vnode_refuse = 1;
	CHECK(VNOP(root, create, .a_dvp = root, .a_vpp = &vp, .a_cnp = NAME("none", CREATE)) == ENFILE && !there(root, "none"), "refused");
	fake_vnode_refuse = 1;
	CHECK(VNOP(root, mkdir, .a_dvp = root, .a_vpp = &vp, .a_cnp = NAME("none", CREATE)) == ENFILE && told(root).va_nlink == 2, "refused");
	CHECK(rm->rm_nodes == nodes, "%llu nodes", rm->rm_nodes);
	unmounted();
}

/* a directory read a piece at a time while what was read is removed */
static void
listed(void)
{
	static unsigned seen[1000];
	off_t position = 0;
	bool end = false;
	char name[32];
	unsigned removed_n = 0;

	mounted(0);
	for (unsigned i = 0; i < 1000; i++) {
		snprintf(name, sizeof(name), "%03u%.*s", i, (int)(i % 20), "-long-name-long-name");
		vnode_put(made(root, name, VREG));
	}
	while (!end) {
		int count = entries(root, &position, 512, seen, &end);

		if (count <= 0) {
			CHECK(end, "%d entries, and not the end", count);
			break;
		}
		for (unsigned i = 0; i < 1000; i += 3) {
			snprintf(name, sizeof(name), "%03u%.*s", i, (int)(i % 20), "-long-name-long-name");
			if (seen[i] == 1 && there(root, name)) {
				CHECK(removed(root, name) == 0, "%s", name);
				removed_n++;
			}
		}
	}
	for (unsigned i = 0; i < 1000; i++) {
		if (seen[i] != 1) {
			CHECK(seen[i] == 1, "%u seen %u times", i, seen[i]);
			break;
		}
	}
	CHECK(removed_n == 334 && told(root).va_data_size == (1000 - 334 + 2) * 32, "%u removed", removed_n);
	/* one made since the end was reached is the next read's */
	vnode_put(made(root, "999-new", VREG));
	CHECK(entries(root, &position, 512, seen, &end) == 1 && end && seen[999] == 2, "made since");
	/* a buffer no entry fits in is not the directory's end */
	position = 0;
	CHECK(entries(root, &position, 8, NULL, &end) == -EINVAL && position == 0, "8 bytes");
	unmounted();
}

static void
attributed(void)
{
	uint8_t *data = bytes(200000, 5), *back = calloc(1, 200000);
	uint64_t before;
	char list[64], name[200];
	vnode_t vp;

	mounted(0);
	vp = made(root, "file", VREG);
	before = rm->rm_pages;
	CHECK(set_attribute(vp, "first", "value", 5, 0) == 0 && set_attribute(vp, "none", "", 0, 0) == 0, "set");
	CHECK(attribute(vp, "first", NULL, 0) == 5 && attribute(vp, "first", back, 100) == 5 && memcmp(back, "value", 5) == 0, "told");
	CHECK(attribute(vp, "none", back, 100) == 0 && attribute(vp, "firs", back, 100) == -ENOATTR, "an empty one, and none");
	CHECK(attribute(vp, "first", back, 4) == -ERANGE, "4 bytes for 5");
	CHECK(attributes(vp, NULL, 0) == 11 && attributes(vp, list, sizeof(list)) == 11 && memcmp(list, "first\0none", 11) == 0, "the names");
	CHECK(attributes(vp, list, 10) == -ERANGE, "10 bytes for 11");
	CHECK(set_attribute(vp, "first", "x", 1, XATTR_CREATE) == EEXIST && set_attribute(vp, "second", "x", 1, XATTR_REPLACE) == ENOATTR, "how");
	/* a large one is read as it was written */
	CHECK(set_attribute(vp, "large", data, 200000, 0) == 0 && rm->rm_pages == before + 13, "%llu pages", rm->rm_pages - before);
	CHECK(attribute(vp, "large", NULL, 0) == 200000, "its size");
	CHECK(attribute(vp, "large", back, 200000) == 200000 && memcmp(back, data, 200000) == 0, "%ld", attribute(vp, "large", back, 200000));
	CHECK(set_attribute(vp, "large", data, 3, 0) == 0 && attribute(vp, "large", back, 100) == 3, "made small");
	CHECK(no_attribute(vp, "large") == 0 && no_attribute(vp, "large") == ENOATTR, "taken away");
	/* and so are many names */
	for (unsigned i = 0; i < 400; i++) {
		snprintf(name, sizeof(name), "%0100u", i);
		CHECK(set_attribute(vp, name, "", 0, 0) == 0, "%u", i);
	}
	CHECK(attributes(vp, NULL, 0) == 11 + 400 * 101 && attributes(vp, (char *)back, 200000) == 11 + 400 * 101, "%ld",
	    attributes(vp, (char *)back, 200000));
	CHECK(set_attribute(vp, "huge", data, RAMFS_MAX_XATTR + 1, 0) == E2BIG, "past the limit");
	fake_refuse_waiting = 1;
	CHECK(set_attribute(vp, "no memory", data, 100, 0) == ENOMEM, "no memory");
	audit("with attributes");
	vnode_put(vp);
	unmounted();
}

static void
clones(void)
{
	uint8_t *data = bytes(100000, 6), *back = calloc(1, 200000);
	uint64_t before;
	vnode_t vp, copy, link, again;
	char where[32];

	mounted(0);
	vp = made(root, "file", VREG);
	CHECK(wrote(vp, 3 * PAGE_SIZE, data, 50000, 0) == 50000 && set_attribute(vp, "large", data, 100000, 0) == 0 &&
	    set_attribute(vp, "small", "value", 5, 0) == 0 && set_attribute(vp, KAUTH_FILESEC_XATTR, "acl", 3, 0) == 0, "the source");
	before = rm->rm_pages;
	CHECK(cloned(vp, root, "copy", &copy) == 0, "cloned");
	CHECK(told(copy).va_data_size == told(vp).va_data_size && told(copy).va_data_alloc == told(vp).va_data_alloc, "its size and its hole");
	CHECK(got(copy, 3 * PAGE_SIZE, back, 50000) == 50000 && memcmp(back, data, 50000) == 0, "its contents");
	CHECK(attribute(copy, "small", back, 100) == 5 && attribute(copy, KAUTH_FILESEC_XATTR, back, 100) == -ENOATTR, "its attributes");
	audit("with a clone");
	/* the one changed, the other as it was */
	CHECK(wrote(copy, 3 * PAGE_SIZE, "other", 5, 0) == 5 && got(vp, 3 * PAGE_SIZE, back, 5) == 5 && memcmp(back, data, 5) == 0, "apart");
	/* a clone's attributes are its own to change: smaller, gone, and the volume no fuller for it */
	CHECK(set_attribute(copy, "large", data, 60000, 0) == 0, "made smaller");
	CHECK(no_attribute(copy, "large") == 0 && no_attribute(copy, "small") == 0, "taken away");
	audit("with a clone's attributes gone");
	CHECK(wrote(copy, 0, "x", 1, 0) == 1, "and written to");
	vnode_put(copy);
	CHECK(removed(root, "copy") == 0 && rm->rm_pages == before, "%llu pages, %llu before", rm->rm_pages, before);
	/* a symlink */
	link = made(root, "link", VLNK);
	CHECK(cloned(link, root, "link2", &copy) == 0, "a symlink cloned");
	{
		struct uio uio = { .base = where, .resid = sizeof(where) };

		CHECK(VNOP(copy, readlink, .a_vp = copy, .a_uio = &uio) == 0 && uio.resid == sizeof(where) - 15 &&
		    memcmp(where, "where/it/points", 15) == 0, "where it points");
	}
	vnode_put(link);
	vnode_put(copy);
	CHECK(cloned(vp, root, "link", &copy) == EEXIST, "onto a name there is");
	audit("after a clone refused");
	/* no room for it, or no memory: nothing is left of it */
	before = rm->rm_nodes;
	rm->rm_max_pages = rm->rm_pages + 2;
	CHECK(cloned(vp, root, "copy", &copy) == ENOSPC && !there(root, "copy") && rm->rm_nodes == before, "no room");
	audit("after a clone without room");
	/* room for its pages and not for its attributes */
	rm->rm_max_pages = rm->rm_pages + 6;
	CHECK(cloned(vp, root, "copy", &copy) == ENOSPC && !there(root, "copy") && rm->rm_nodes == before, "no room for its attributes");
	audit("after a clone without room for its attributes");
	rm->rm_max_pages = 10000;
	for (unsigned i = 1; i < 4; i++) {
		fake_refuse_waiting = i;
		CHECK(cloned(vp, root, "copy", &copy) == ENOMEM && !there(root, "copy") && rm->rm_nodes == before, "no memory (%u)", i);
		audit("after a clone without memory");
	}
	fake_refuse_waiting = 0;
	CHECK(look(root, "file", &again) == 0 && again == vp, "the source");
	vnode_put(again);
	vnode_put(vp);
	unmounted();
}

/* a directory with more names than one small allocation holds, and one in another, cloned with all that is in them */
static void
cloned_trees(void)
{
	vnode_t dir, sub, vp, copy, found;
	uint64_t nodes, pages;
	uint8_t back[8];
	char name[64];

	mounted(0);
	dir = made(root, "tree", VDIR);
	for (unsigned i = 0; i < 1500; i++) {
		snprintf(name, sizeof(name), "%040u", i);
		vp = made(dir, name, VREG);
		CHECK(wrote(vp, 0, name, 40, 0) == 40, "%s", name);
		vnode_put(vp);
	}
	sub = made(dir, "sub", VDIR);
	vnode_put(made(sub, "link", VLNK));
	vp = made(sub, "file", VREG);
	CHECK(wrote(vp, 0, "text", 4, 0) == 4 && set_attribute(vp, KAUTH_FILESEC_XATTR, "acl", 3, 0) == 0, "below");
	vnode_put(vp);
	nodes = rm->rm_nodes;
	pages = rm->rm_pages;
	CHECK(cloned(dir, sub, "inside", &copy) == EINVAL, "into itself");
	CHECK(cloned(dir, root, "copy", &copy) == 0 && rm->rm_nodes == 2 * nodes - 1, "%llu nodes of %llu", rm->rm_nodes, nodes);
	CHECK(told(copy).va_data_size == told(dir).va_data_size && told(copy).va_nlink == 3, "its names");
	snprintf(name, sizeof(name), "%040u", 1234);
	CHECK(look(copy, name, &vp) == 0 && got(vp, 38, back, 8) == 2 && memcmp(back, "34", 2) == 0, "a file of it");
	vnode_put(vp);
	CHECK(look(copy, "sub", &found) == 0 && look(found, "file", &vp) == 0 && got(vp, 0, back, 8) == 4 &&
	    attribute(vp, KAUTH_FILESEC_XATTR, back, 8) == 3 && there(found, "link"), "below");
	vnode_put(vp);
	vnode_put(found);
	vnode_put(copy);
	audit("with a tree cloned");
	/* no room for all of it: said, nothing held, and what there is can be removed */
	rm->rm_max_pages = rm->rm_pages + pages / 2;
	CHECK(cloned(dir, root, "part", &copy) == ENOSPC && copy == NULLVP, "no room");
	audit("with a part of a tree");
	vnode_put(sub);
	vnode_put(dir);
	unmounted();
}

/* a directory of many names: each is found, whatever was renamed or removed before */
static void
crowd(void)
{
	enum { NAMES = 20000 };
	struct timespec from, to;
	vnode_t dir, vp;
	char name[32], other[32];

	mounted(0);
	dir = made(root, "many", VDIR);
	clock_gettime(CLOCK_MONOTONIC, &from);
	for (unsigned i = 0; i < NAMES; i++) {
		snprintf(name, sizeof(name), "name-%u", i);
		vnode_put(made(dir, name, VREG));
	}
	for (unsigned i = 0; i < NAMES; i += 2) {
		snprintf(name, sizeof(name), "name-%u", i);
		snprintf(other, sizeof(other), "other-%u", i);
		CHECK(i % 4 == 0 ? removed(dir, name) == 0 : renamed(dir, name, i % 8 == 2 ? dir : root, other, 0) == 0, "%s", name);
	}
	for (unsigned i = 0; i < NAMES; i++) {
		snprintf(name, sizeof(name), "name-%u", i);
		snprintf(other, sizeof(other), "other-%u", i);
		CHECK(there(dir, name) == (i % 2 != 0) && there(dir, other) == (i % 8 == 2) && there(root, other) == (i % 8 == 6), "%s", name);
	}
	clock_gettime(CLOCK_MONOTONIC, &to);
	fprintf(stderr, "  %d names made, half renamed or removed, all looked up: %ld ms\n", NAMES,
	    (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
	/* a name of one directory is not another's */
	vp = made(root, "name-1", VREG);
	CHECK(removed(root, "name-1") == 0 && there(dir, "name-1"), "the same name in two directories");
	vnode_put(vp);
	vnode_put(dir);
	unmounted();
}

/* many pages, with holes given back here and there: each page is its file's alone */
static void
slabs(void)
{
	enum { FILES = 40, PAGES = 200 };
	uint32_t *back = calloc(1, PAGE_SIZE), *data = calloc(1, PAGE_SIZE);
	vnode_t vp[FILES];
	struct timespec from, to;
	char name[16];

	mounted(20000);
	clock_gettime(CLOCK_MONOTONIC, &from);
	for (unsigned f = 0; f < FILES; f++) {
		snprintf(name, sizeof(name), "%u", f);
		vp[f] = made(root, name, VREG);
		for (unsigned p = 0; p < PAGES; p++) {
			data[0] = data[PAGE_SIZE / 4 - 1] = 1 + f * PAGES + p;
			CHECK(wrote(vp[f], p * PAGE_SIZE, data, PAGE_SIZE, 0) == PAGE_SIZE, "written");
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &to);
	fprintf(stderr, "  %d pages written: %ld us\n", FILES * PAGES, (to.tv_sec - from.tv_sec) * 1000000 + (to.tv_nsec - from.tv_nsec) / 1000);
	CHECK(ramfs_nslabs == (FILES * PAGES + RAMFS_SLAB_PAGES - 1) / RAMFS_SLAB_PAGES, "%u slabs", ramfs_nslabs);
	data[0] = data[PAGE_SIZE / 4 - 1] = 0;
	for (unsigned f = 0; f < FILES; f++) {
		for (unsigned p = f % 3; p < PAGES; p += 3) {
			CHECK(wrote(vp[f], p * PAGE_SIZE, data, PAGE_SIZE, 0) == PAGE_SIZE, "a hole");
		}
	}
	/* pages given out again are zero, but for what is written in them */
	for (unsigned f = 0; f < FILES; f++) {
		for (unsigned p = f % 3; p < PAGES; p += 6) {
			CHECK(wrote(vp[f], p * PAGE_SIZE + 4, "\1", 1, 0) == 1, "again");
		}
	}
	for (unsigned f = 0; f < FILES; f++) {
		for (unsigned p = 0; p < PAGES; p++) {
			const bool hole = p % 3 == f % 3, again = hole && (p - f % 3) % 6 == 0;
			const uint32_t is = hole ? 0 : 1 + f * PAGES + p;

			CHECK(got(vp[f], p * PAGE_SIZE, back, PAGE_SIZE) == PAGE_SIZE && back[0] == is && back[PAGE_SIZE / 4 - 1] == is &&
			    back[1] == again && back[2] == 0, "file %u, page %u: %u %u", f, p, back[0], back[1]);
		}
		vnode_put(vp[f]);
	}
	unmounted();
}

/* directories one in another, more of them than a stack has room for: unmounted on a stack of the kernel's size */
static void *
unmounted_there(void *none)
{
	unmounted();
	return none;
}

static void
deep(void)
{
	pthread_attr_t attributes_of;
	pthread_t thread;
	vnode_t dir;

	mounted(0);
	dir = root;
	vnode_get(root);
	for (unsigned i = 0; i < 5000; i++) {
		vnode_t next = made(dir, "d", VDIR);

		vnode_put(made(dir, "file", VREG));
		vnode_put(dir);
		dir = next;
	}
	vnode_put(dir);
	pthread_attr_init(&attributes_of);
	CHECK(pthread_attr_setstacksize(&attributes_of, 64 * 1024) == 0, "a small stack");
	CHECK(pthread_create(&thread, &attributes_of, unmounted_there, NULL) == 0, "a thread");
	pthread_join(thread, NULL);
}

/* files written, cut, mapped, cloned, moved and let go at random, beside what each must hold */
static void
anything(void)
{
	enum { FILES = 6, ROOM = 12 * PAGE_SIZE };
	static struct { uint8_t data[ROOM]; size_t size; bool there; vnode_t vp; bool mapped; } is[FILES];
	uint8_t *back = malloc(ROOM), *data = malloc(ROOM);
	char name[8], to[8];

	srandom(20261223);
	mounted(60);
	for (unsigned step = 0; step < 60000 && failures == 0; step++) {
		const unsigned f = (unsigned)random() % FILES, g = (unsigned)random() % FILES;
		const size_t at = (size_t)random() % ROOM, size = 1 + (size_t)random() % (random() % 2 ? 300 : 3 * PAGE_SIZE);
		const size_t length = MIN(size, ROOM - at);

		snprintf(name, sizeof(name), "%u", f);
		snprintf(to, sizeof(to), "%u", g);
		if (!is[f].there) {
			is[f].vp = made(root, name, VREG);
			is[f].there = true;
			is[f].mapped = false;
			is[f].size = 0;
			memset(is[f].data, 0, ROOM);
			continue;
		}
		switch (random() % 9) {
		case 0:
		case 1: {
			long n;

			memset(data, random() % 3 ? 1 + (int)(random() % 255) : 0, length);
			n = wrote(is[f].vp, at, data, length, 0);
			CHECK(n == -ENOSPC || (n > 0 && (size_t)n <= length), "step %u: %ld", step, n);
			if (n > 0) {
				memcpy(is[f].data + at, data, (size_t)n);
				is[f].size = MAX(is[f].size, at + (size_t)n);
			}
			break;
		}
		case 2:
			CHECK(cut(is[f].vp, at) == 0, "step %u: cut to %zu", step, at);
			if (at < is[f].size) {
				memset(is[f].data + at, 0, ROOM - at);
			}
			is[f].size = at;
			break;
		case 3:
			if (at < is[f].size && rm->rm_pages + 12 < rm->rm_max_pages) {
				if (!is[f].mapped) {
					(void)VNOP(is[f].vp, mmap, .a_vp = is[f].vp, .a_fflags = VM_PROT_WRITE);
					is[f].mapped = true;
				}
				*fake_mapped(is[f].vp, at, true) = is[f].data[at] = (uint8_t)random();
			}
			break;
		case 4:
			vnode_put(is[f].vp);
			fake_evict(is[f].vp);
			CHECK(look(root, name, &is[f].vp) == 0, "step %u: %s", step, name);
			is[f].mapped = false;
			break;
		case 5:
			if (!is[g].there && cloned(is[f].vp, root, to, &is[g].vp) == 0) {
				memcpy(is[g].data, is[f].data, ROOM);
				is[g].size = is[f].size;
				is[g].there = true;
				is[g].mapped = false;
			}
			break;
		case 6:
			vnode_put(is[f].vp);
			CHECK(removed(root, name) == 0, "step %u: %s", step, name);
			is[f].there = false;
			break;
		case 7:
			if (f != g && is[g].there && random() % 2) {
				CHECK(renamed(root, name, root, to, VFS_RENAME_SWAP) == 0, "step %u: %s and %s", step, name, to);
				__typeof__(is[0]) *kept = malloc(sizeof(*kept));
				*kept = is[f];
				is[f] = is[g];
				is[g] = *kept;
				free(kept);
			} else if (f != g) {
				if (is[g].there) {
					vnode_put(is[g].vp);
				}
				CHECK(renamed(root, name, root, to, 0) == 0, "step %u: %s to %s", step, name, to);
				is[g] = is[f];
				is[f].there = false;
			}
			break;
		default:
			if (at < is[f].size) {
				const long n = got(is[f].vp, at, back, length);

				CHECK(n == (long)MIN(length, is[f].size - at) && memcmp(back, is[f].data + at, (size_t)n) == 0, "step %u: read", step);
				CHECK(*fake_mapped(is[f].vp, at, false) == is[f].data[at], "step %u: through a mapping", step);
			}
			break;
		}
		if (step % 64 == 0) {
			audit("at random");
		}
	}
	for (unsigned f = 0; f < FILES; f++) {
		if (is[f].there) {
			CHECK(got(is[f].vp, 0, back, ROOM) == (long)is[f].size && memcmp(back, is[f].data, is[f].size) == 0, "file %u at the end", f);
			vnode_put(is[f].vp);
		}
	}
	unmounted();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "files", files }, { "sizes", sizes }, { "full", full }, { "mappings", mappings }, { "names", names }, { "lives", lives },
		{ "listed", listed }, { "attributed", attributed }, { "clones", clones }, { "cloned_trees", cloned_trees }, { "crowd", crowd },
		{ "slabs", slabs }, { "deep", deep }, { "anything", anything },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}

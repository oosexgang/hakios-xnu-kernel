/*
 * What a program asks of files, as VFS asks it of a file system (vfs.h's VNOP), for the tests of the file systems: a
 * name looked up, a file made, written, read, cut, renamed, cloned, its attributes. It is asked by `asking`,
 * the superuser unless a test changes it, on the one mounted volume, whose root directory is `root`.
 */
#ifndef FAKEVFS_CALLS_H
#define FAKEVFS_CALLS_H

#include "vfs.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct fake_mount volume;
static vnode_t root;
static struct fake_vfs_context as_root = { 0 }, as_user = { 501 };
static struct fake_vfs_context *asking = &as_root;      /* whom the calls below are made for */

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
	return VNOP(dir, lookup, .a_dvp = dir, .a_vpp = vpp, .a_cnp = NAME(name, LOOKUP), .a_context = asking);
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
		error = VNOP(dir, mkdir, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = asking);
	} else if (type == VLNK) {
		error = VNOP(dir, symlink, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va,
		    .a_target = (char *)(uintptr_t)"where/it/points", .a_context = asking);
	} else {
		error = VNOP(dir, create, .a_dvp = dir, .a_vpp = &vp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = asking);
	}
	CHECK(error == 0, "%s made: %d", name, error);
	return vp;
}

/* bytes moved, or an errno negated */
static long
wrote(vnode_t vp, uint64_t offset, const void *data, size_t size, int flags)
{
	struct uio uio = { .base = (char *)(uintptr_t)data, .resid = size, .to_kernel = true, .offset = (off_t)offset };
	int error = VNOP(vp, write, .a_vp = vp, .a_uio = &uio, .a_ioflag = flags, .a_context = asking);

	return error ? -error : (long)(size - uio.resid);
}

static long
got(vnode_t vp, uint64_t offset, void *data, size_t size)
{
	struct uio uio = { .base = data, .resid = size, .offset = (off_t)offset };
	int error = VNOP(vp, read, .a_vp = vp, .a_uio = &uio, .a_context = asking);

	return error ? -error : (long)(size - uio.resid);
}

static int
cut(vnode_t vp, uint64_t size)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_data_size, size);
	return VNOP(vp, setattr, .a_vp = vp, .a_vap = &va, .a_context = asking);
}

static struct vnode_attr
told(vnode_t vp)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	CHECK(VNOP(vp, getattr, .a_vp = vp, .a_vap = &va, .a_context = asking) == 0, "attributes");
	return va;
}

static int
removed(vnode_t dir, const char *name)
{
	vnode_t vp;
	int error = look(dir, name, &vp);

	if (error == 0) {
		error = vnode_vtype(vp) == VDIR ?
		    VNOP(dir, rmdir, .a_dvp = dir, .a_vp = vp, .a_cnp = NAME(name, DELETE), .a_context = asking) :
		    VNOP(dir, remove, .a_dvp = dir, .a_vp = vp, .a_cnp = NAME(name, DELETE), .a_context = asking);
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
		.a_tcnp = NAME(to, RENAME), .a_flags = flags, .a_context = asking) :
	    VNOP(fvp, rename, .a_fdvp = fdir, .a_fvp = fvp, .a_fcnp = NAME(from, DELETE), .a_tdvp = tdir, .a_tvp = tvp,
		.a_tcnp = NAME(to, RENAME), .a_context = asking);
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

	return VNOP(vp, setxattr, .a_vp = vp, .a_name = name, .a_uio = &uio, .a_options = options, .a_context = asking);
}

/* bytes, or an errno negated */
static long
attribute(vnode_t vp, const char *name, void *data, size_t room)
{
	struct uio uio = { .base = data, .resid = room };
	size_t size = 0;
	int error = VNOP(vp, getxattr, .a_vp = vp, .a_name = name, .a_uio = data != NULL ? &uio : NULL, .a_size = &size, .a_context = asking);

	return error ? -error : data != NULL ? (long)(room - uio.resid) : (long)size;
}

static long
attributes(vnode_t vp, char *names, size_t room)
{
	struct uio uio = { .base = names, .resid = room };
	size_t size = 0;
	int error = VNOP(vp, listxattr, .a_vp = vp, .a_uio = names != NULL ? &uio : NULL, .a_size = &size, .a_context = asking);

	return error ? -error : names != NULL ? (long)(room - uio.resid) : (long)size;
}

static int
no_attribute(vnode_t vp, const char *name)
{
	return VNOP(vp, removexattr, .a_vp = vp, .a_name = name, .a_context = asking);
}

static int
cloned(vnode_t from, vnode_t dir, const char *name, vnode_t *vpp)
{
	struct vnode_attr va;

	*vpp = NULLVP;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0755);
	return VNOP(from, clonefile, .a_fvp = from, .a_dvp = dir, .a_vpp = vpp, .a_cnp = NAME(name, CREATE), .a_vap = &va, .a_context = asking);
}

/* the names a read of the directory gives from *POSITION on, each counted into SEEN (names of digits); entries, or -errno */
static int
entries(vnode_t dir, off_t *position, size_t room, unsigned *seen, bool *end)
{
	char buffer[PAGE_SIZE] __attribute__((aligned(8)));
	struct uio uio = { .base = buffer, .resid = room, .offset = *position };
	int eof = 0, count = 0, error;
	size_t at = 0;

	error = VNOP(dir, readdir, .a_vp = dir, .a_uio = &uio, .a_eofflag = &eof, .a_numdirent = &count, .a_context = asking);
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

static long
target(vnode_t vp, char *into, size_t room)
{
	struct uio uio = { .base = into, .resid = room };
	int error = VNOP(vp, readlink, .a_vp = vp, .a_uio = &uio, .a_context = asking);

	return error ? -error : (long)(room - uio.resid);
}

/*
 * Everything a program has copied out to it -- a directory's entries (DIR), a file's bytes and its attributes (FILE, with
 * one called "one"), a link (LINK) -- into a buffer that is a private mapping of BUFFER, a file of the same volume: the copy
 * faults, and the page comes in through the file system's own pagein, on the thread that copies.
 */
static void
copied_into(vnode_t buffer, vnode_t dir, vnode_t file, vnode_t link)
{
	char into[PAGE_SIZE];
	off_t position = 0;
	bool end = false;

	fake_buffer_of = buffer;
	CHECK(entries(dir, &position, sizeof(into), NULL, &end) > 2, "a directory read");
	CHECK(attributes(file, into, sizeof(into)) > 0, "attributes listed");
	CHECK(attribute(file, "one", into, sizeof(into)) == 1, "an attribute");
	CHECK(target(link, into, sizeof(into)) > 0, "a link");
	CHECK(got(file, 0, into, 100) == 100, "a file");
	CHECK(got(buffer, 0, into, 6) == 6, "the mapped file itself");
	fake_buffer_of = NULLVP;
}

/* SIZE bytes, none of them zero (a page of zeros is a hole), different for each SEED */
static uint8_t *
bytes(size_t size, unsigned seed)
{
	uint8_t *data = malloc(size);

	for (size_t i = 0; i < size; i++) {
		data[i] = (uint8_t)(1 + (i * 31 + seed * 7 + (i >> 11)) % 255);         /* (never 0: a page of zeros is a hole) */
	}
	return data;
}

#endif /* FAKEVFS_CALLS_H */

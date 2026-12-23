/*
 * dsuput (arch/um/gsi/dsuput.c), compiled as it is: the GSI put on a phone's userdata. The test is the phone: its files are
 * under a new directory, and its userdata is the blocks those files were allocated, in pieces that lie apart. What is
 * written to a file is read from userdata where its extents say, as first-stage init reads it, and lp_metadata is read here
 * by a reader of the test's own.
 *
 *   dsuput_test SCENARIO           one scenario a process
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/statfs.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the phone ---- */

#define MB              (1ULL << 20)
#define F2FS            0xF2F52010u
#define PIECE           (3 * MB)                /* a file's blocks lie in pieces of that much, a gap after every second */
#define PIECES          256

struct block_piece { ino_t file; uint64_t logical, physical, length; };
static struct phone {                           /* (shared with the processes dsuput runs in) */
	struct block_piece piece[PIECES];
	int pieces;
	uint64_t next;                          /* where on userdata the next piece lies */
	uint64_t free;                          /* /data's room */
	bool encrypted;                         /* userdata holds other bytes than the files show */
	bool resizer_stopped;                   /* a resizer began that adb's end would have stopped */
	int resized;
} *phone;
static char root[64];
static ino_t userdata_ino;

static const char *
at(const char *path)
{
	static char full[4][512];
	static int turn;
	char *f = full[turn++ % 4];

	snprintf(f, sizeof(full[0]), "%s%s", strncmp(path, root, strlen(root)) == 0 ? "" : root, path);
	return f;
}

static ino_t
ino_of(int fd)
{
	struct stat st;

	return fstat(fd, &st) == 0 ? st.st_ino : 0;
}

static void
allocate(ino_t file, uint64_t from, uint64_t to)
{
	while (from < to) {
		const uint64_t n = to - from < PIECE ? to - from : PIECE;

		if (phone->pieces == PIECES) {
			abort();
		}
		phone->piece[phone->pieces++] = (struct block_piece){ file, from, phone->next, n };
		phone->next += n + (phone->pieces % 2 ? 0 : MB);
		phone->free -= n;
		from += n;
	}
}

static uint64_t
allocated(ino_t file)
{
	uint64_t n = 0;

	for (int i = 0; i < phone->pieces; i++) {
		n += phone->piece[i].file == file ? phone->piece[i].length : 0;
	}
	return n;
}

static void
gone(ino_t file)
{
	int n = 0;

	for (int i = 0; i < phone->pieces; i++) {
		if (phone->piece[i].file != file) {
			phone->piece[n++] = phone->piece[i];
		} else {
			phone->free += phone->piece[i].length;
		}
	}
	phone->pieces = n;
}

/* the file whose inode it is, opened */
static int
open_ino(ino_t file)
{
	static const char *const dirs[] = { "/data/gsi/dsu/", "/data/gsi/dsu/dsu/" };

	for (int i = 0; i < 2; i++) {
		DIR *d = opendir(at(dirs[i]));

		for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
			char path[512];
			struct stat st;

			snprintf(path, sizeof(path), "%s%s", at(dirs[i]), e->d_name);
			if (stat(path, &st) == 0 && st.st_ino == file) {
				closedir(d);
				return open(path, O_RDWR);
			}
		}
		if (d != NULL) {
			closedir(d);
		}
	}
	return -1;
}

/* userdata itself, read or written: the files' blocks where they lie */
static ssize_t
userdata_io(void *buf, size_t n, uint64_t off, bool write_)
{
	for (int i = 0; i < phone->pieces; i++) {
		const struct block_piece p = phone->piece[i];

		if (p.physical <= off && off < p.physical + p.length) {
			const uint64_t in = off - p.physical, left = p.length - in;
			const int fd = open_ino(p.file);
			ssize_t k;

			n = n < left ? n : left;
			k = write_ ? pwrite(fd, buf, n, (off_t)(p.logical + in)) : pread(fd, buf, n, (off_t)(p.logical + in));
			close(fd);
			for (ssize_t j = 0; phone->encrypted && !write_ && j < k; j++) {
				((uint8_t *)buf)[j] ^= 0x55;
			}
			return k;
		}
	}
	errno = EIO;                            /* (dsuput has no business there) */
	return -1;
}

/* ---- what dsuput asks of Linux ---- */

static int
fake_open(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode;

	va_start(ap, flags);
	mode = (mode_t)va_arg(ap, int);
	va_end(ap);
	return open(at(path), flags, mode);
}

static int
fake_unlink(const char *path)
{
	struct stat st;

	if (stat(at(path), &st) == 0) {
		gone(st.st_ino);
	}
	return unlink(at(path));
}

static int
fake_stat(const char *path, struct stat *st)
{
	const int r = stat(at(path), st);

	if (r == 0 && st->st_ino == userdata_ino) {
		st->st_mode = S_IFBLK | 0600;
		st->st_rdev = st->st_dev;       /* (/data straight on it) */
	}
	return r;
}

static int
fake_fstat(int fd, struct stat *st)
{
	const int r = fstat(fd, st);

	st->st_blocks = (blkcnt_t)(allocated(st->st_ino) / 512);
	return r;
}

static int
fake_statfs_(const char *path, struct statfs *fs)
{
	(void)path;
	*fs = (struct statfs){ .f_type = (long)F2FS, .f_bsize = 4096, .f_blocks = 100000 * MB / 4096,
		.f_bavail = phone->free / 4096 };
	return 0;
}

static int
fake_fallocate(int fd, int mode, off_t off, off_t len)
{
	struct stat st;
	uint64_t has;

	(void)mode;
	if (off < 0 || len <= 0 || off + len < 0) {
		errno = EINVAL;
		return -1;
	}
	fstat(fd, &st);
	has = allocated(st.st_ino);
	if ((uint64_t)(off + len) > has) {
		if ((uint64_t)(off + len) - has > phone->free) {
			errno = ENOSPC;
			return -1;
		}
		allocate(st.st_ino, has, (uint64_t)(off + len));
	}
	return off + len > st.st_size ? ftruncate(fd, off + len) : 0;
}

static int
fiemap(int fd, struct fiemap *fm)
{
	const ino_t file = ino_of(fd);
	uint32_t n = 0, last = 0;

	for (int i = 0; i < phone->pieces; i++) {
		const struct block_piece p = phone->piece[i];

		if (p.file != file || p.logical + p.length <= fm->fm_start) {
			continue;
		}
		if (n < fm->fm_extent_count && n < 2) {         /* (two at a time: it is to ask again) */
			fm->fm_extents[n++] = (struct fiemap_extent){ .fe_logical = p.logical, .fe_physical = p.physical,
				.fe_length = p.length };
			last = (uint32_t)i;
		}
	}
	if (n != 0 && phone->piece[last].logical + phone->piece[last].length == allocated(file)) {
		fm->fm_extents[n - 1].fe_flags = FIEMAP_EXTENT_LAST;
	}
	fm->fm_mapped_extents = n;
	return 0;
}

static int
fake_ioctl(int fd, unsigned long request, void *arg)
{
	switch (request) {
	case FS_IOC_FIEMAP: return fiemap(fd, arg);
	case FS_IOC_GETFLAGS: *(int *)arg = FS_NOCOW_FL; return 0;
	case BLKSSZGET: *(int *)arg = 4096; return 0;
	case BLKIOMIN: *(unsigned *)arg = 4096; return 0;
	case BLKALIGNOFF: *(int *)arg = 0; return 0;
	case BLKGETSIZE64: *(uint64_t *)arg = 100000 * MB; return 0;
	default:                                        /* (f2fs's: pinned, and moved never) */
		*(uint32_t *)arg = 0;
		return 0;
	}
}

static ssize_t
fake_pread(int fd, void *buf, size_t n, off_t off)
{
	return ino_of(fd) == userdata_ino ? userdata_io(buf, n, (uint64_t)off, false) : pread(fd, buf, n, off);
}

static ssize_t
fake_pwrite(int fd, const void *buf, size_t n, off_t off)
{
	return ino_of(fd) == userdata_ino ? userdata_io((void *)(uintptr_t)buf, n, (uint64_t)off, true) :
	    pwrite(fd, buf, n, off);
}

static void f2fs_made(int fd, uint64_t bytes, bool unmounted);

/* the phone's own tools */
static int
fake_execv(const char *tool, char *const argv[])
{
	int last = 0;

	while (argv[last + 1] != NULL) {
		last++;
	}
	if (strcmp(tool, "/system/bin/resize.f2fs") == 0) {
		struct stat st;
		const int fd = open(at(argv[last]), O_RDWR);

		phone->resizer_stopped |= signal(SIGHUP, SIG_DFL) != SIG_IGN;
		fstat(fd, &st);
		f2fs_made(fd, (uint64_t)st.st_size, true);
		phone->resized++;
	}
	_exit(0);
}

#define open(...)               fake_open(__VA_ARGS__, 0)
#define unlink(p)               fake_unlink(p)
#define rename(a, b)            rename(at(a), at(b))
#define mkdir(p, m)             mkdir(at(p), m)
#define stat(p, s)              fake_stat(p, s)
#define fstat(f, s)             fake_fstat(f, s)
#define statfs(p, s)            fake_statfs_(p, s)
#define access(p, m)            (strncmp(p, "/system/bin/", 12) == 0 ? 0 : access(at(p), m))
#define opendir(p)              opendir(at(p))
#define fallocate(f, m, o, l)   fake_fallocate(f, m, o, l)
#define ioctl(f, r, a)          fake_ioctl(f, r, a)
#define pread(f, b, n, o)       fake_pread(f, b, n, o)
#define pwrite(f, b, n, o)      fake_pwrite(f, b, n, o)
#define pipe2(p, f)             pipe(p)
#define execl(...)              _exit(0)
#define execv(t, a)             fake_execv(t, a)
#define geteuid()               0
#define sync()                  ((void)0)
#define fsync(f)                ((void)(f), 0)
#define posix_fadvise(...)      0
#ifndef O_DIRECT
#define O_DIRECT                0
#endif
#define USERDATA_LEAST          1u
#define main                    dsuput_main
#include "../arch/um/gsi/dsuput.c"
#undef main
#undef open
#undef unlink
#undef rename
#undef mkdir
#undef stat
#undef fstat
#undef access
#undef opendir
#undef pread
#undef pwrite

/* dsuput run on the phone: its exit's status, or 128 and the signal that ended it; what it said is in said */
static char said[8192];

static int
run(const char *input, ...)
{
	char *argv[8] = { "dsuput" }, log[96];
	int argc = 1, status;
	ssize_t n;
	pid_t pid;
	va_list ap;

	va_start(ap, input);
	while ((argv[argc] = va_arg(ap, char *)) != NULL) {
		argc++;
	}
	va_end(ap);
	snprintf(log, sizeof(log), "%s/said", root);
	if ((pid = fork()) == 0) {
		dup2(open(log, O_RDWR | O_CREAT | O_TRUNC, 0600), 2);
		dup2(open(input != NULL ? input : "/dev/null", O_RDONLY), 0);
		exit(dsuput_main(argc, argv));
	}
	waitpid(pid, &status, 0);
	const int fd = open(log, O_RDONLY);
	n = read(fd, said, sizeof(said) - 1);
	close(fd);
	said[n > 0 ? n : 0] = 0;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* ---- the test's own hands ---- */

#define IMAGE_SIZE      (10 * MB + 8192)
static uint8_t image[IMAGE_SIZE], other[IMAGE_SIZE], back[IMAGE_SIZE];
static char image_path[96], patch_path[96];

static void
put(const char *path, const void *data, size_t n)
{
	const int fd = open(at(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0 || write(fd, data, n) != (ssize_t)n) {
		perror(path);
		exit(2);
	}
	close(fd);
}

static size_t
get(const char *path, void *data, size_t most)
{
	const int fd = open(at(path), O_RDONLY);
	const ssize_t n = fd < 0 ? 0 : read(fd, data, most);

	if (fd >= 0) {
		close(fd);
	}
	return n > 0 ? (size_t)n : 0;
}

static bool
there(const char *path)
{
	return access(at(path), F_OK) == 0;
}

static uint32_t
u32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* partition I of lp_metadata's as init would map it: how many bytes, the first of them (at most most) read from userdata */
static uint64_t
mapped(int i, const char *name, uint8_t *data, uint64_t most)
{
	static uint8_t m[1 << 18];
	const size_t n = get("/metadata/gsi/dsu/dsu/lp_metadata", m, sizeof(m));
	const uint8_t *h = m + 4096, *t = h + 128, *p = t + u32(h + 80) + 52 * i;
	uint64_t size = 0, got = 0;

	if (n < 4096 + 128 || strcmp((const char *)p, name) != 0) {
		return 0;
	}
	for (uint32_t e = u32(p + 40); e < u32(p + 40) + u32(p + 44); e++) {
		const uint8_t *x = t + u32(h + 92) + 24 * e;
		const uint64_t length = u32(x) * 512ULL, from = (u32(x + 12) | (uint64_t)u32(x + 16) << 32) * 512;

		for (uint64_t k = 0; k < length && got < most;) {
			const ssize_t r = userdata_io(data + got, most - got < length - k ? most - got : length - k, from + k,
			    false);
			if (r <= 0) {
				return 0;
			}
			k += (uint64_t)r;
			got += (uint64_t)r;
		}
		size += length;
	}
	return size;
}

static bool
nothing_installed(void)
{
	return !there("/metadata/gsi/dsu/install_status") && !there("/metadata/gsi/dsu/dsu/lp_metadata") &&
	    !there("/data/gsi/dsu/system_gsi.img") && !there("/data/gsi/dsu/system_gsi.img.0000") &&
	    !there("/data/gsi/dsu/userdata_gsi.img.0000") && phone->pieces == 0;
}

static void
installed(void)
{
	CHECK(run(NULL, "-u", "16", image_path, NULL) == 0, "%s", said);
}

/* an f2fs of so many bytes as far as dsuput looks: its superblock, and its two checkpoints, the second the newer */
static void
f2fs_made(int fd, uint64_t bytes, bool unmounted)
{
	uint8_t b[4096] = { 0 };
	const uint32_t super[] = { F2FS, 0, 0, 0, 12, 9 }, cp_at = 512, count = (uint32_t)(bytes >> 12);

	memcpy(b + 1024, super, sizeof(super));
	memcpy(b + 1024 + 36, &count, 4);
	memcpy(b + 1024 + 76, &cp_at, 4);
	pwrite(fd, b, sizeof(b), 0);
	for (uint32_t k = 0; k < 2; k++) {
		const uint32_t version = 7 + k, flags = k == 1 && !unmounted ? 0 : 1, blocks = 2, sum_at = 4092;
		uint32_t sum;

		memset(b, 0, sizeof(b));
		memcpy(b, &version, 4);
		memcpy(b + 132, &flags, 4);
		memcpy(b + 136, &blocks, 4);
		memcpy(b + 164, &sum_at, 4);
		sum = f2fs_crc(b, sum_at);
		memcpy(b + sum_at, &sum, 4);
		pwrite(fd, b, sizeof(b), (off_t)(cp_at + 512 * k) << 12);
		pwrite(fd, b, sizeof(b), (off_t)(cp_at + 512 * k + 1) << 12);
	}
}

static void
userdata_has_f2fs(uint64_t bytes, bool unmounted)
{
	const int fd = open(at("/data/gsi/dsu/userdata_gsi.img.0000"), O_RDWR);

	f2fs_made(fd, bytes, unmounted);
	close(fd);
}

/* the patch from image to other (arch/um/gsi/mkpatch.py's) */
static void
patch_made(void)
{
	static uint8_t p[IMAGE_SIZE + 4096];
	struct patch_head *ph = (struct patch_head *)p;
	struct patch_entry *pe = (struct patch_entry *)(p + sizeof(*ph));
	uint32_t count = 0;
	size_t n;

	for (uint64_t off = 0; off < IMAGE_SIZE; off += CHUNK) {
		const size_t k = IMAGE_SIZE - off < CHUNK ? IMAGE_SIZE - off : CHUNK;

		if (memcmp(image + off, other + off, k) != 0) {
			pe[count].index = (uint32_t)(off / CHUNK);
			pe[count].length = (uint32_t)k;
			sha256(image + off, k, pe[count].old_digest);
			sha256(other + off, k, pe[count++].new_digest);
		}
	}
	memcpy(ph->magic, "HKPATCH1", 8);
	ph->image_size = IMAGE_SIZE;
	ph->count = count;
	ph->chunk = CHUNK;
	sha256(other, IMAGE_SIZE, ph->image_digest);
	n = sizeof(*ph) + count * sizeof(*pe);
	for (uint32_t i = 0; i < count; i++) {
		memcpy(p + n, other + (uint64_t)pe[i].index * CHUNK, pe[i].length);
		n += pe[i].length;
	}
	put(patch_path, p, n);
}

/* ---- scenarios ---- */

/* the image and zeros after it, where lp_metadata says; the marks that make the next boot take it, once; and not over it */
static void
install(void)
{
	char text[32] = "";

	installed();
	CHECK(mapped(0, "system_gsi", back, IMAGE_SIZE) == IMAGE_SIZE && memcmp(back, image, IMAGE_SIZE) == 0, "the image");
	memset(back, 1, MB);
	CHECK(mapped(1, "userdata_gsi", back, MB) == 16 * MB && back[0] == 0 && back[MB - 1] == 0, "its userdata, zeros");
	CHECK(get("/metadata/gsi/dsu/install_status", text, 31) == 1 && text[0] == '0', "%s", text);
	CHECK(there("/metadata/gsi/dsu/one_shot_boot") && there("/metadata/gsi/dsu/active"), "for one boot");
	CHECK(run(NULL, image_path, NULL) == 1 && strstr(said, "installed already"), "%s", said);
	CHECK(run(NULL, "-r", NULL) == 0 && nothing_installed(), "removed: %s", said);
	CHECK(run(image_path, "-u", "16", "-", "10493952", NULL) == 0, "from standard input: %s", said);
}

/* an image cut short, a longer one, and a userdata that does not hold what its files show: nothing is left */
static void
install_fails(void)
{
	CHECK(run(image_path, "-u", "16", "-", "10498048", NULL) == 1 && nothing_installed(), "%s", said);
	CHECK(run(image_path, "-u", "16", "-", "10489856", NULL) == 1 && nothing_installed(), "%s", said);
	phone->encrypted = true;
	CHECK(run(NULL, "-u", "16", image_path, NULL) == 1 && strstr(said, "does not hold") && nothing_installed(), "%s", said);
	phone->encrypted = false;
	phone->free = 2048 * MB + 20 * MB;
	CHECK(run(NULL, "-u", "16", image_path, NULL) == 1 && strstr(said, "free") && nothing_installed(), "%s", said);
}

/* sizes that are none, or more than there is */
static void
numbers(void)
{
	static const char *const none[] = { "17592186044416", "-1", "0", "", "16x", "99999999999999999999999" };

	for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
		CHECK(run(NULL, "-u", none[i], image_path, NULL) == 1 && strstr(said, "at least") && nothing_installed(),
		    "-u %s: %s", none[i], said);
	}
	CHECK(run(image_path, "-u", "16", "-", "-4096", NULL) != 0 && strstr(said, "whole 4 KiB") && nothing_installed(), "%s", said);
	CHECK(run(image_path, "-u", "16", "-", "18446744073709547520", NULL) == 1 && strstr(said, "free") && nothing_installed(),
	    "%s", said);
}

/* what gsid has installed: more images, in a directory of the slot's, some in several pieces; other files are left */
static void
remove_gsids(void)
{
	static const char dir[] = "/data/gsi/dsu/dsu/", *const images[] = { "system_gsi.img", "system_gsi.img.0000",
		"system_gsi.img.0001", "product_gsi.img", "product_gsi.img.0000", "userdata_gsi.img", "userdata_gsi.img.0000" };
	char path[128];

	mkdir(at("/data/gsi"), 0755);
	mkdir(at("/data/gsi/dsu"), 0755);
	mkdir(at(dir), 0755);
	mkdir(at("/metadata/gsi/dsu/dsu"), 0755);
	put("/metadata/gsi/dsu/dsu/install_dir", dir, strlen(dir));
	put("/metadata/gsi/dsu/install_status", "0", 1);
	for (size_t i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
		snprintf(path, sizeof(path), "%s%s", dir, images[i]);
		put(path, "x", 1);
	}
	put("/data/gsi/dsu/dsu/system_gsi.img.backup", "x", 1);
	CHECK(run(NULL, "-r", NULL) == 0, "%s", said);
	for (size_t i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
		snprintf(path, sizeof(path), "%s%s", dir, images[i]);
		CHECK(!there(path), "%s is still there", images[i]);
	}
	CHECK(there("/data/gsi/dsu/dsu/system_gsi.img.backup") && !there("/metadata/gsi/dsu/install_status"), "no more than that");
	CHECK(run(NULL, "-r", NULL) == 0, "once more: %s", said);
}

/* booted once more; not when the files' blocks have moved since */
static void
enable(void)
{
	installed();
	unlink(at("/metadata/gsi/dsu/install_status"));
	CHECK(run(NULL, "-e", NULL) == 0 && there("/metadata/gsi/dsu/install_status"), "%s", said);
	unlink(at("/metadata/gsi/dsu/install_status"));
	phone->piece[1].physical = phone->next;
	CHECK(run(NULL, "-e", NULL) == 1 && strstr(said, "no longer") && !there("/metadata/gsi/dsu/install_status"), "%s", said);
}

/* an lp_metadata that is damaged: said, whichever of its bytes it is, and nothing made of it */
static void
damaged(void)
{
	static const size_t where[] = { 4096 + 13, 4096 + 81, 4096 + 86, 4096 + 94, 4096 + 98, 4096 + 128 + 43, 4096 + 128 + 46,
		4096 + 128 + 110 };
	static const char lp[] = "/metadata/gsi/dsu/dsu/lp_metadata";
	static uint8_t m[1 << 18];

	installed();
	const size_t n = get(lp, m, sizeof(m));
	unlink(at("/metadata/gsi/dsu/install_status"));
	for (size_t i = 0; i < sizeof(where) / sizeof(where[0]); i++) {
		m[where[i]] ^= 0x40;
		put(lp, m, n);
		m[where[i]] ^= 0x40;
		CHECK(run(NULL, "-e", NULL) == 1 && !there("/metadata/gsi/dsu/install_status"), "byte %zu: %s", where[i], said);
		CHECK(run(NULL, "-g", "20", NULL) == 1 && phone->resized == 0, "byte %zu: %s", where[i], said);
	}
	put(lp, m, 4096 + 200);
	CHECK(run(NULL, "-e", NULL) == 1, "cut short: %s", said);
	put(lp, m, n);
	CHECK(run(NULL, "-e", NULL) == 0, "whole again: %s", said);
}

/* the image made the next one: all of its pieces or none, and again after a stop */
static void
patch(void)
{
	installed();
	memcpy(other, image, IMAGE_SIZE);
	other[5] ^= 1;
	other[IMAGE_SIZE - 1] ^= 1;
	patch_made();
	CHECK(run(NULL, "-p", patch_path, NULL) == 0 && strstr(said, "2 pieces written"), "%s", said);
	CHECK(mapped(0, "system_gsi", back, IMAGE_SIZE) == IMAGE_SIZE && memcmp(back, other, IMAGE_SIZE) == 0, "the next image");
	CHECK(run(NULL, "-p", patch_path, NULL) == 0 && strstr(said, "already"), "%s", said);

	const int fd = open(at("/data/gsi/dsu/system_gsi.img.0000"), O_RDWR);
	pwrite(fd, image, CHUNK, 0);                    /* (the first is still the old one) */
	CHECK(run(NULL, "-p", patch_path, NULL) == 0 && strstr(said, "1 pieces written"), "%s", said);
	pwrite(fd, image, CHUNK, 0);
	pwrite(fd, "another", 7, IMAGE_SIZE - 7);
	CHECK(run(NULL, "-p", patch_path, NULL) == 1 && strstr(said, "not the image"), "%s", said);
	pread(fd, back, CHUNK, 0);
	CHECK(memcmp(back, image, CHUNK) == 0, "and none of it is written");

	/* a phone whose userdata has the image through its encryption: the file is what is written */
	pwrite(fd, image, IMAGE_SIZE, 0);
	phone->encrypted = true;
	CHECK(run(NULL, "-p", patch_path, NULL) == 0, "%s", said);
	pread(fd, back, IMAGE_SIZE, 0);
	CHECK(memcmp(back, other, IMAGE_SIZE) == 0, "the next image in the file");
	close(fd);
}

/* its userdata made bigger: what it holds is kept, lp_metadata has all of it, and its f2fs is resized by a program that
 * adb's end does not stop */
static void
grow(void)
{
	installed();
	CHECK(run(NULL, "-g", "20", NULL) == 0 && mapped(1, "userdata_gsi", back, MB) == 20 * MB, "no file system yet: %s", said);
	userdata_has_f2fs(20 * MB, false);
	CHECK(run(NULL, "-g", "32", NULL) == 1 && strstr(said, "cleanly") && mapped(1, "userdata_gsi", back, 0) == 20 * MB,
	    "%s", said);
	userdata_has_f2fs(20 * MB, true);
	CHECK(run(NULL, "-g", "32", NULL) == 0 && phone->resized == 1, "%s", said);
	CHECK(mapped(1, "userdata_gsi", back, 8192) == 32 * MB && u32(back + 1024) == F2FS && u32(back + 1024 + 36) == 8192,
	    "32 MB, and an f2fs of them");
	CHECK(!phone->resizer_stopped, "the resizer would be stopped by adb's end");
	CHECK(mapped(0, "system_gsi", back, IMAGE_SIZE) == IMAGE_SIZE && memcmp(back, image, IMAGE_SIZE) == 0, "the image");
	CHECK(run(NULL, "-g", "32", NULL) == 0 && strstr(said, "already") && phone->resized == 1, "%s", said);
	CHECK(run(NULL, "-g", "16", NULL) == 1 && strstr(said, "never smaller"), "%s", said);
}

/* a -g that was stopped once its blocks were allocated goes on, though /data has no room for as many again */
static void
grow_again(void)
{
	struct stat st;

	installed();
	stat(at("/data/gsi/dsu/userdata_gsi.img.0000"), &st);
	allocate(st.st_ino, 16 * MB, 64 * MB);
	truncate(at("/data/gsi/dsu/userdata_gsi.img.0000"), 64 * MB);
	phone->free = 100000 * MB / 20 + 10 * MB;
	CHECK(run(NULL, "-g", "128", NULL) == 1 && strstr(said, "64 MB more are needed"), "%s", said);
	CHECK(run(NULL, "-g", "64", NULL) == 0 && mapped(1, "userdata_gsi", back, 0) == 64 * MB, "%s", said);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "install", install }, { "install_fails", install_fails }, { "numbers", numbers },
		{ "remove_gsids", remove_gsids }, { "enable", enable }, { "damaged", damaged }, { "patch", patch },
		{ "grow", grow }, { "grow_again", grow_again },
	};
	static const char *const dirs[] = { "/data", "/metadata", "/metadata/gsi", "/metadata/gsi/dsu", "/dev", "/dev/block",
		"/dev/block/by-name" };
	struct stat st;

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
			continue;
		}
		if (strcmp(argv[1], scenarios[i].name) != 0) {
			continue;
		}
		snprintf(root, sizeof(root), "/tmp/dsuput_test.XXXXXX");
		if (mkdtemp(root) == NULL) {
			perror(root);
			return 2;
		}
		phone = mmap(NULL, sizeof(*phone), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
		phone->free = 90000 * MB;
		phone->next = 5000 * MB;                /* (past 4 GB: a number of 32 bits is not enough) */
		for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
			mkdir(at(dirs[d]), 0755);
		}
		put(USERDATA, "", 0);
		stat(at(USERDATA), &st);
		userdata_ino = st.st_ino;
		for (size_t k = 0; k < IMAGE_SIZE; k++) {
			image[k] = (uint8_t)((k * 2654435761u) >> 13);
		}
		snprintf(image_path, sizeof(image_path), "%s/image", root);
		snprintf(patch_path, sizeof(patch_path), "%s/patch", root);
		put(image_path, image, IMAGE_SIZE);
		scenarios[i].run();
		if (fork() == 0) {
			execlp("rm", "rm", "-r", "-f", root, (char *)NULL);
			_exit(1);
		}
		wait(NULL);
		fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
		return failures != 0;
	}
	return argc < 2 ? 0 : 2;
}

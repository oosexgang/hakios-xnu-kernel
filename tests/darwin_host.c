/*
 * The few of Linux's calls var_store_test.c and init_test.c make, for a host that is a Mac. Those tests declare the host's C
 * library themselves, at Linux's numbers, since the program under test has Darwin's names for other things; here the same
 * names take Linux's numbers and ask macOS. On Linux this file is empty.
 */
#ifdef __APPLE__
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#define LINUX_AT_FDCWD          (-100)
#define LINUX_AT_NOFOLLOW       0x100
#define LINUX_AT_EMPTY_PATH     0x1000

/* struct statx, as the tests have it */
struct linux_time { int64_t sec; uint32_t nsec; int32_t reserved; };
struct linux_statx {
	uint32_t mask, blksize;
	uint64_t attributes;
	uint32_t nlink, uid, gid;
	uint16_t mode, spare0;
	uint64_t ino, size, blocks, attributes_mask;
	struct linux_time atime, btime, ctime, mtime;
	uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
	uint64_t spare[14];
};

int *__errno_location(void);
int statx(int dirfd, const char *path, int flags, unsigned mask, struct linux_statx *x);

int *
__errno_location(void)
{
	return &errno;
}

static struct linux_time
linux_time(struct timespec t)
{
	return (struct linux_time){ .sec = t.tv_sec, .nsec = (uint32_t)t.tv_nsec };
}

int
statx(int dirfd, const char *path, int flags, unsigned mask, struct linux_statx *x)
{
	struct stat s;
	int rc;

	if (flags & LINUX_AT_EMPTY_PATH && path[0] == 0) {
		rc = fstat(dirfd, &s);
	} else {
		rc = fstatat(dirfd == LINUX_AT_FDCWD ? AT_FDCWD : dirfd, path, &s,
		    flags & LINUX_AT_NOFOLLOW ? AT_SYMLINK_NOFOLLOW : 0);
	}
	if (rc != 0) {
		return rc;
	}
	memset(x, 0, sizeof(*x));
	x->mask = mask;
	x->blksize = (uint32_t)s.st_blksize;
	x->nlink = s.st_nlink;
	x->uid = s.st_uid;
	x->gid = s.st_gid;
	x->mode = s.st_mode;
	x->ino = s.st_ino;
	x->size = (uint64_t)s.st_size;
	x->blocks = (uint64_t)s.st_blocks;
	x->atime = linux_time(s.st_atimespec);
	x->btime = linux_time(s.st_birthtimespec);
	x->ctime = linux_time(s.st_ctimespec);
	x->mtime = linux_time(s.st_mtimespec);
	x->rdev_major = (uint32_t)major(s.st_rdev);
	x->rdev_minor = (uint32_t)minor(s.st_rdev);
	x->dev_major = (uint32_t)major(s.st_dev);
	x->dev_minor = (uint32_t)minor(s.st_dev);
	return 0;
}

/* (in front of the C library's for this program alone, which is what finds the real one) */
int
open(const char *path, int flags, ...)
{
	static const struct { int linux_flag, flag; } table[] = {
		{ 0x40, O_CREAT }, { 0x80, O_EXCL }, { 0x200, O_TRUNC }, { 0x400, O_APPEND }, { 0x4000, O_DIRECTORY },
		{ 0x8000, O_NOFOLLOW },                 /* (the last two are arm64's: the tests pick them the same way) */
#ifndef __aarch64__
		{ 0x10000, O_DIRECTORY }, { 0x20000, O_NOFOLLOW },
#endif
	};
	int host = flags & 3, mode = 0;
	va_list arguments;

	for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		host |= flags & table[i].linux_flag ? table[i].flag : 0;
	}
	if (host & O_CREAT) {
		va_start(arguments, flags);
		mode = va_arg(arguments, int);
		va_end(arguments);
	}
	return openat(AT_FDCWD, path, host, mode);
}

int
utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
	int (*real)(int, const char *, const struct timespec[2], int);

	*(void **)&real = dlsym(RTLD_NEXT, "utimensat");
	return real(dirfd == LINUX_AT_FDCWD ? AT_FDCWD : dirfd, path, times, flags & LINUX_AT_NOFOLLOW ? AT_SYMLINK_NOFOLLOW : 0);
}
#else
typedef int darwin_host_is_for_a_mac;
#endif

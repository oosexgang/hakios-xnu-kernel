/*
 * Host tests of userland/init/to_bench.c, as it is, over files that are a table of the test's: what --watch hands over as files
 * come, change and are still being written, and that it ends when the device is full. A second of its waiting is a step
 * of the story told in t_usleep.
 */
#ifdef __clang__
#pragma clang diagnostic ignored "-Wincompatible-library-redeclaration"  /* (libmini's strerror gives a const string) */
#endif
#define main to_bench_main
#define errno to_bench_errno            /* (the host's errno is not a plain int) */
#define open t_open
#define close t_close
#define read t_read
#define write t_write
#define lstat t_lstat
#define getdirentries t_getdirentries
#define usleep t_usleep
#define OUT "/out"
#include "../userland/init/to_bench.c"
#undef main
#undef errno

int to_bench_errno;
void exit(int status) __attribute__((noreturn));

static struct file {
	const char *dir, *name;         /* (name NULL: none) */
	const char *bytes;              /* NULL: a directory */
	int time;
} fs[8];
static int failures, second;
static char device[4096];
static size_t device_used, device_room;
static struct { int used, directory, done; size_t at; char path[128]; } fds[8];

#define CHECK(what, ok) do { if (!(ok)) { printf("FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)

static struct file *
find(const char *path)
{
	for (unsigned i = 0; i < 8; i++) {
		char full[128];

		if (fs[i].name != NULL) {
			size_t d = strlen(fs[i].dir);

			memcpy(full, fs[i].dir, d);
			full[d] = '/';
			memcpy(full + d + 1, fs[i].name, strlen(fs[i].name) + 1);
			if (strcmp(full, path) == 0) {
				return &fs[i];
			}
		}
	}
	return NULL;
}

int
t_open(const char *path, int flags, int mode)
{
	struct file *f = find(path);

	(void)flags, (void)mode;
	for (int fd = 3; fd < 8; fd++) {
		if (!fds[fd].used) {
			if (strcmp(path, OUT) != 0 && strcmp(path, "/cache") != 0 && f == NULL) {
				return -1;
			}
			memset(&fds[fd], 0, sizeof(fds[fd]));
			fds[fd].used = 1;
			fds[fd].directory = strcmp(path, "/cache") == 0 || (f != NULL && f->bytes == NULL);
			memcpy(fds[fd].path, path, strlen(path) + 1);
			return fd;
		}
	}
	CHECK("every file closed again", 0);
	exit(1);
}

int t_close(int fd) { fds[fd].used = 0; return 0; }

ssize_t
t_read(int fd, void *to, size_t size)
{
	struct file *f = find(fds[fd].path);
	size_t left = f != NULL ? strlen(f->bytes) - fds[fd].at : 0;

	size = size < left ? size : left;
	memcpy(to, f->bytes + fds[fd].at, size);
	fds[fd].at += size;
	return (ssize_t)size;
}

ssize_t
t_write(int fd, const void *from, size_t size)
{
	CHECK("only the device is written", strcmp(fds[fd].path, OUT) == 0);
	size = size < device_room - device_used ? size : device_room - device_used;
	memcpy(device + device_used, from, size);
	device_used += size;
	return size != 0 ? (ssize_t)size : -1;
}

int
t_lstat(const char *path, struct stat *st)
{
	struct file *f = find(path);

	memset(st, 0, sizeof(*st));
	if (f == NULL) {
		return -1;
	}
	st->st_mode = f->bytes != NULL ? S_IFREG : S_IFDIR;
	st->st_size = f->bytes != NULL ? (off_t)strlen(f->bytes) : 0;
	st->st_mtimespec.tv_sec = f->time;
	return 0;
}

/* one name a call: the walk into a directory comes between two calls for the one it is in */
ssize_t
t_getdirentries(int fd, void *to, size_t size, off_t *position)
{
	(void)size;
	for (; fds[fd].done < 8; fds[fd].done++) {
		struct file *f = &fs[fds[fd].done];

		if (f->name != NULL && strcmp(f->dir, fds[fd].path) == 0) {
			struct dirent *d = to;

			memset(d, 0, sizeof(*d));
			d->d_reclen = sizeof(*d);
			memcpy(d->d_name, f->name, strlen(f->name) + 1);
			fds[fd].done++;
			(*position)++;
			return sizeof(*d);
		}
	}
	return 0;
}

static int
count(const char *what)
{
	int n = 0;

	for (size_t i = 0; i + strlen(what) <= device_used; i++) {
		n += memcmp(device + i, what, strlen(what)) == 0;
	}
	return n;
}

int
t_usleep(unsigned microseconds)
{
	CHECK("it waits by the second", microseconds == 1000000);
	switch (++second) {
	case 1:
		CHECK("the two files that were there", count("RWF1") == 2 && count("onefirst") == 1 && count("twoinner") == 1);
		break;
	case 2:         /* (every 2 seconds: nothing has changed) */
		fs[3] = (struct file){ "/cache/501", "three.stage.77.tmp", "half", 5 };
		break;
	case 4:
		CHECK("nothing twice, and nothing half written", count("RWF1") == 2);
		fs[3] = (struct file){ "/cache/501", "three.stage", "whole", 6 };
		fs[0].bytes = "again";
		fs[0].time = 9;
		break;
	case 6:
		CHECK("the new one, and the one that changed", count("RWF1") == 4 && count("three.stagewhole") == 1 &&
		    count("oneagain") == 1);
		device_room = device_used + 20;
		fs[4] = (struct file){ "/cache", "four", "does not fit", 7 };
		break;
	case 9:
		CHECK("it ends when the device is full", 0);
		exit(1);
	}
	return 0;
}

int
main(void)
{
	char *watch[] = { "to_bench", "--watch", "2", "/cache", "/none", NULL }, *once[] = { "to_bench", "/cache", NULL };

	fs[0] = (struct file){ "/cache", "one", "first", 1 };
	fs[1] = (struct file){ "/cache", "501", NULL, 1 };
	fs[2] = (struct file){ "/cache/501", "two", "inner", 1 };
	device_room = sizeof(device);
	CHECK("watching ends well", to_bench_main(5, watch, NULL) == 0);
	CHECK("it ended because the device was full", device_used == device_room);

	watching = 0;
	device_used = 0;
	device_room = sizeof(device);
	CHECK("once", to_bench_main(2, once, NULL) == 0);
	CHECK("once: every file, in the directories in it too", count("RWF1") == 4);
	printf(failures ? "to_bench_test: %d failed\n" : "to_bench_test: ok\n", failures);
	return failures != 0;
}

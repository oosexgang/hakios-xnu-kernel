/*
 * to_bench: the files of a directory, for the bench, through /dev/hakios-out (bsd/dev/board/audio.c, boot-arg
 * out_mb=N). The loader hands what was written to the host after the run ("bench out"), where
 * darwin/tools/bench-out.py makes files of it again: the way off a phone with no network.
 *
 *   to_bench [--wait SECS] DIR...   each regular file directly in each DIR (no deeper), after SECS seconds
 *
 * Each file is one record: "RWF1", the name's length (32 bits), the file's (64 bits), the name, the bytes. When the
 * device is full the last record is cut short; the host drops it.
 */
#include "mini.h"

#define OUT     "/dev/hakios-out"

static char buf[1 << 16];
static char names[1 << 16];

static int
put_file(int out, const char *dir, const char *name, uint64_t *bytes)
{
	char path[1024], head[16];
	size_t dl = strlen(dir), nl = strlen(name);
	struct stat st;
	int fd;
	uint32_t len = (uint32_t)nl;
	uint64_t size, left;

	if (dl + 1 + nl + 1 > sizeof(path)) {
		return 0;
	}
	memcpy(path, dir, dl);
	path[dl] = '/';
	memcpy(path + dl + 1, name, nl + 1);
	if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
		return 0;
	}
	fd = open(path, O_RDONLY, 0);
	if (fd < 0) {
		return 0;
	}
	size = (uint64_t)st.st_size;
	memcpy(head, "RWF1", 4);
	memcpy(head + 4, &len, 4);
	memcpy(head + 8, &size, 8);
	/* (a short write is the end: the device is full) */
	if (write(out, head, 16) != 16 || write(out, name, nl) != (ssize_t)nl) {
		close(fd);
		return -1;
	}
	for (left = size; left > 0;) {
		ssize_t n = read(fd, buf, left < sizeof(buf) ? left : sizeof(buf));

		if (n <= 0) {
			/* (shorter than it said: zeros for the rest, the host sees the size it was told) */
			memset(buf, 0, sizeof(buf));
			n = (ssize_t)(left < sizeof(buf) ? left : sizeof(buf));
		}
		if (write(out, buf, (size_t)n) != n) {
			close(fd);
			return -1;
		}
		left -= (uint64_t)n;
	}
	close(fd);
	*bytes += 16 + nl + size;
	return 1;
}

static int
scan_dir(int out, const char *dir, int depth, int *files, uint64_t *bytes)
{
	char sub[1024];
	int dfd = open(dir, O_RDONLY, 0), done = 0;
	off_t position = 0;
	ssize_t n;

	if (dfd < 0) {
		return -2;
	}
	while (!done && (n = getdirentries(dfd, names, sizeof(names), &position)) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct dirent *d = (struct dirent *)(names + at);
			struct stat st;

			at += d->d_reclen;
			if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
				continue;
			}
			size_t dl = strlen(dir), nl = strlen(d->d_name);
			if (depth > 0 && dl + 1 + nl + 1 <= sizeof(sub)) {
				memcpy(sub, dir, dl);
				sub[dl] = '/';
				memcpy(sub + dl + 1, d->d_name, nl + 1);
				if (lstat(sub, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) {
					if (scan_dir(out, sub, depth - 1, files, bytes) < 0) {
						done = 1;
						break;
					}
					continue;
				}
			}
			int r = put_file(out, dir, d->d_name, bytes);

			if (r < 0) {
				done = 1;
				break;
			}
			*files += r;
		}
	}
	close(dfd);
	return done ? -1 : 0;
}

int
main(int argc, char **argv, char **envp)
{
	int out, i = 1, files = 0;
	uint64_t bytes = 0;

	(void)envp;
	if (argc > 2 && strcmp(argv[1], "--wait") == 0) {
		int secs = 0;

		for (const char *p = argv[2]; *p >= '0' && *p <= '9'; p++) {
			secs = secs * 10 + (*p - '0');
		}
		for (; secs > 0; secs--) {
			usleep(1000000);
		}
		i = 3;
	}
	if (i >= argc) {
		dprintf(2, "usage: to_bench [--wait SECS] DIR...\n");
		return 2;
	}
	out = open(OUT, O_WRONLY, 0);
	if (out < 0) {
		dprintf(2, "to_bench: %s: %s (boot-arg out_mb=N makes it)\n", OUT, strerror(errno));
		return 1;
	}
	for (; i < argc; i++) {
		int r = scan_dir(out, argv[i], 1, &files, &bytes);

		if (r == -2) {
			printf("to_bench: %s: %s\n", argv[i], strerror(errno));
			continue;
		}
		if (r == -1) {
			printf("to_bench: %s is full\n", OUT);
			break;
		}
		printf("to_bench: %s: so far %d files, %llu bytes\n", argv[i], files, (unsigned long long)bytes);
	}
	close(out);
	return 0;
}

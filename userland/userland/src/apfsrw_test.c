/*
 * The read-write APFS volume (bsd/miscfs/apfs/apfs_rw.c) tried through the system calls, against a model in memory:
 * files written in pieces, past their end (holes), through shared mappings; truncated both ways; renamed, over a
 * name and swapped; linked; removed while open (and still read through the descriptor); directories made and
 * removed; symbolic links; extended attributes short and long; clones; fsync and F_FULLFSYNC. Everything is read
 * back and compared now and then, and after the volume is unmounted and mounted again.
 *
 *   apfsrw_test DIR OPS [SEED] [TEMPLATE]
 *
 * DIR (made if missing) is where /dev/ufs_darwin_var is mounted read-write for the test; the device gets the empty
 * volume of TEMPLATE first if its block 0 is no container (userland/tools/apfs/mkvarapfs.py's file). Everything the
 * test makes is under DIR/t; what was there is removed first. Exit status 0: no difference anywhere.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <unistd.h>

#define DEV     "/dev/ufs_darwin_var"
#define RAW     "/dev/rufs_darwin_var"
#define NF      160
#define ND      12
#define MAXSZ   (600 * 1024)

static uint32_t rng = 1;

static uint32_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

struct mfile {
	int      used;
	int      dir;           /* the directory of its first name (names: below) */
	char     name[32];
	uint8_t *data;
	size_t   size;
	int      nx;
	char     xn[3][16];
	uint8_t *xv[3];
	size_t   xl[3];
	int      link;          /* another name of the same file: its index, or -1 */
	int      symlink;
	char     target[64];
};

static struct mfile F[NF];
static int dir_used[ND];
static char root[512];
static int counter;

static void
path_of(int i, char *out, size_t room)
{
	snprintf(out, room, "%s/t/d%d/%s", root, F[i].dir, F[i].name);
}

static int
fail(const char *what, const char *path)
{
	printf("FAIL: %s %s: %s\n", what, path, strerror(errno));
	return 1;
}

/* files sharing data with I (hard links): the same buffer, updated together */
static void
share(int i, uint8_t *data, size_t size)
{
	F[i].data = data;
	F[i].size = size;
	for (int k = 0; k < NF; k++) {
		if (k != i && F[k].used && F[k].link == i) {
			F[k].data = data;
			F[k].size = size;
		}
	}
}

static int
owner_of(int i)
{
	return F[i].link >= 0 ? F[i].link : i;
}

static int
verify_all(const char *when)
{
	int bad = 0;
	char p[700];

	for (int i = 0; i < NF; i++) {
		struct stat st;

		if (!F[i].used) {
			continue;
		}
		path_of(i, p, sizeof(p));
		if (F[i].symlink) {
			char t[128];
			ssize_t n = readlink(p, t, sizeof(t) - 1);

			if (n < 0 || (size_t)n != strlen(F[i].target) || memcmp(t, F[i].target, (size_t)n) != 0) {
				printf("DIFF (%s): %s: link\n", when, p);
				bad++;
			}
			continue;
		}
		{
			int o = owner_of(i), fd = open(p, O_RDONLY);
			uint8_t *got;
			ssize_t n;

			if (fd < 0 || fstat(fd, &st) != 0) {
				printf("DIFF (%s): %s: %s\n", when, p, strerror(errno));
				bad++;
				if (fd >= 0) {
					close(fd);
				}
				continue;
			}
			got = malloc(F[o].size + 1);
			n = pread(fd, got, F[o].size + 1, 0);
			if ((size_t)st.st_size != F[o].size || n != (ssize_t)F[o].size || memcmp(got, F[o].data, F[o].size) != 0) {
				size_t at = 0;

				while (n > 0 && at < (size_t)n && at < F[o].size && got[at] == F[o].data[at]) {
					at++;
				}
				printf("DIFF (%s): %s: size %lld (model %zu), read %zd, first difference at %zu\n", when, p,
				    (long long)st.st_size, F[o].size, n, at);
				bad++;
			}
			free(got);
			for (int x = 0; x < F[o].nx; x++) {
				uint8_t *v = malloc(F[o].xl[x] + 1);
				ssize_t l = fgetxattr(fd, F[o].xn[x], v, F[o].xl[x] + 1, 0, 0);

				if (l != (ssize_t)F[o].xl[x] || memcmp(v, F[o].xv[x], F[o].xl[x]) != 0) {
					printf("DIFF (%s): %s: xattr %s (%zd, model %zu)\n", when, p, F[o].xn[x], l, F[o].xl[x]);
					bad++;
				}
				free(v);
			}
			close(fd);
		}
	}
	/* every directory lists what the model has in it, and nothing else */
	for (int d = 0; d < ND; d++) {
		DIR *dp;
		struct dirent *e;
		int want = 0, got = 0;

		if (!dir_used[d]) {
			continue;
		}
		for (int i = 0; i < NF; i++) {
			want += F[i].used && F[i].dir == d;
		}
		snprintf(p, sizeof(p), "%s/t/d%d", root, d);
		if ((dp = opendir(p)) == NULL) {
			printf("DIFF (%s): %s: %s\n", when, p, strerror(errno));
			bad++;
			continue;
		}
		while ((e = readdir(dp)) != NULL) {
			got += strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
		}
		closedir(dp);
		if (got != want) {
			printf("DIFF (%s): %s: %d entries, the model %d\n", when, p, got, want);
			bad++;
		}
	}
	printf("verify (%s): %d differences\n", when, bad);
	return bad;
}

static int
do_mount(void)
{
	if (mount("apfs", root, 0, (void *)(DEV ",rw")) != 0) {
		return fail("mount", root);
	}
	return 0;
}

static int
format_if_needed(const char *tmpl)
{
	static uint8_t buf[65536];
	int fd = open(RAW, O_RDWR), tfd;
	struct {
		char magic[8];
		uint32_t version, bs;
		uint64_t blocks;
		uint32_t runs, pad;
		uint64_t hash;
	} __attribute__((packed)) head;

	if (fd < 0) {
		return fail("open", RAW);
	}
	if (pread(fd, buf, 4096, 0) != 4096) {
		return fail("read", RAW);
	}
	if (memcmp(buf + 32, "NXSB", 4) == 0) {
		close(fd);
		printf("a container is there already\n");
		return 0;
	}
	if (tmpl == NULL || (tfd = open(tmpl, O_RDONLY)) < 0 || read(tfd, &head, sizeof(head)) != sizeof(head) ||
	    memcmp(head.magic, "HKVAPFS1", 8) != 0) {
		printf("FAIL: no container on %s and no template to make one\n", RAW);
		return 1;
	}
	{
		uint64_t data_at = sizeof(head) + (uint64_t)head.runs * 16;

		for (uint32_t r = 0; r < head.runs; r++) {
			uint64_t run[2];

			pread(tfd, run, 16, (off_t)(sizeof(head) + r * 16));
			for (uint64_t done = 0; done < run[1] * 4096;) {
				size_t n = (size_t)(run[1] * 4096 - done > sizeof(buf) ? sizeof(buf) : run[1] * 4096 - done);

				if (pread(tfd, buf, n, (off_t)data_at) != (ssize_t)n || pwrite(fd, buf, n, (off_t)(run[0] * 4096 + done)) !=
				    (ssize_t)n) {
					return fail("write", RAW);
				}
				data_at += n;
				done += n;
			}
		}
	}
	close(tfd);
	close(fd);
	printf("the empty volume written (%llu blocks)\n", (unsigned long long)head.blocks);
	return 0;
}

static void
rm_tree(const char *path)
{
	DIR *dp = opendir(path);
	struct dirent *e;

	if (dp == NULL) {
		unlink(path);
		return;
	}
	while ((e = readdir(dp)) != NULL) {
		char p[1024];

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
			continue;
		}
		snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
		if (e->d_type == DT_DIR) {
			rm_tree(p);
		} else {
			unlink(p);
		}
	}
	closedir(dp);
	rmdir(path);
}

static double
now_s(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1e6;
}

static void
speed(void)
{
	char p[700];
	size_t mb = 64, chunk = 1 << 20;
	uint8_t *buf = malloc(chunk);
	double t0, t1, t2;
	int fd;

	for (size_t i = 0; i < chunk; i++) {
		buf[i] = (uint8_t)rnd();
	}
	snprintf(p, sizeof(p), "%s/t/speed", root);
	fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
	t0 = now_s();
	for (size_t i = 0; i < mb; i++) {
		write(fd, buf, chunk);
	}
	fcntl(fd, F_FULLFSYNC);
	t1 = now_s();
	/* out of the page cache, then read from the volume */
	{
		void *m = mmap(NULL, mb * chunk, PROT_READ, MAP_SHARED, fd, 0);

		if (m != MAP_FAILED) {
			msync(m, mb * chunk, MS_INVALIDATE);
			munmap(m, mb * chunk);
		}
	}
	lseek(fd, 0, SEEK_SET);
	for (size_t i = 0; i < mb; i++) {
		read(fd, buf, chunk);
	}
	t2 = now_s();
	close(fd);
	unlink(p);
	printf("speed: %zu MB written and committed in %.2f s (%.1f MB/s), read in %.2f s (%.1f MB/s)\n", mb, t1 - t0,
	    mb / (t1 - t0), t2 - t1, mb / (t2 - t1));
	free(buf);
}

int
main(int argc, char **argv)
{
	int ops, bad = 0;
	char p[700], q[700];

	if (argc < 3) {
		printf("usage: apfsrw_test DIR OPS [SEED] [TEMPLATE]\n");
		return 2;
	}
	strlcpy(root, argv[1], sizeof(root));
	if (strcmp(argv[2], "bench") == 0) {
		/* metadata: N small files made, looked at, removed -- the time of each kind */
		int n = argc > 3 ? atoi(argv[3]) : 1000;
		static uint8_t small[1024];
		double t0, t1, t2, t3;

		mkdir(root, 0755);
		if (do_mount() != 0) {
			return 1;
		}
		snprintf(p, sizeof(p), "%s/b", root);
		rm_tree(p);
		mkdir(p, 0755);
		t0 = now_s();
		for (int i = 0; i < n; i++) {
			int fd;

			snprintf(q, sizeof(q), "%s/b/file%06d", root, i);
			if ((fd = open(q, O_RDWR | O_CREAT | O_EXCL, 0644)) < 0) {
				return fail("create", q);
			}
			write(fd, small, sizeof(small));
			close(fd);
		}
		t1 = now_s();
		{
			static char text[4096];
			size_t len = sizeof(text) - 1;

			if (sysctlbyname("kern.apfs_rw", text, &len, NULL, 0) == 0) {
				text[len] = 0;
				printf("after the creates:\n%s", text);
			}
		}
		for (int i = 0; i < n; i++) {
			struct stat st;

			snprintf(q, sizeof(q), "%s/b/file%06d", root, i);
			if (stat(q, &st) != 0) {
				return fail("stat", q);
			}
		}
		t2 = now_s();
		for (int i = 0; i < n; i++) {
			snprintf(q, sizeof(q), "%s/b/file%06d", root, i);
			if (unlink(q) != 0) {
				return fail("unlink", q);
			}
		}
		sync();
		t3 = now_s();
		printf("bench: %d files: create+write 1 KB %.0f us each, stat %.0f us, unlink %.0f us (sync included)\n", n,
		    (t1 - t0) * 1e6 / n, (t2 - t1) * 1e6 / n, (t3 - t2) * 1e6 / n);
		{
			static char text[4096];
			size_t len = sizeof(text) - 1;

			if (sysctlbyname("kern.apfs_rw", text, &len, NULL, 0) == 0) {
				text[len] = 0;
				printf("%s", text);
			}
		}
		rmdir(p);
		unmount(root, 0);
		return 0;
	}
	ops = atoi(argv[2]);
	rng = argc > 3 ? (uint32_t)atoi(argv[3]) : 1;
	if (rng == 0) {
		rng = 1;
	}
	mkdir(root, 0755);
	if (format_if_needed(argc > 4 ? argv[4] : NULL) != 0 || do_mount() != 0) {
		return 1;
	}
	snprintf(p, sizeof(p), "%s/t", root);
	rm_tree(p);
	if (mkdir(p, 0755) != 0) {
		return fail("mkdir", p);
	}
	for (int d = 0; d < ND; d++) {
		snprintf(p, sizeof(p), "%s/t/d%d", root, d);
		if (mkdir(p, 0755) != 0) {
			return fail("mkdir", p);
		}
		dir_used[d] = 1;
	}
	for (int op = 0; op < ops; op++) {
		uint32_t what = rnd() % 100;
		int i = (int)(rnd() % NF);

		if (what < 18) {                                        /* create, write in pieces (some past a hole) */
			size_t size = rnd() % 3 == 0 ? 0 : rnd() % MAXSZ;
			uint8_t *data = calloc(1, size + 1);
			int fd;

			if (F[i].used) {
				continue;
			}
			for (size_t b = 0; b < size; b++) {
				data[b] = (uint8_t)(rnd() >> 7);
			}
			if (rnd() % 4 == 0 && size > 8192) {
				size_t h0 = rnd() % (size / 2), h1 = h0 + rnd() % (size / 2);

				memset(data + h0, 0, h1 - h0);  /* (a hole: never written) */
			}
			memset(&F[i], 0, sizeof(F[i]));
			F[i].used = 1;
			F[i].link = -1;
			F[i].dir = (int)(rnd() % ND);
			snprintf(F[i].name, sizeof(F[i].name), "f%d", counter++);
			path_of(i, p, sizeof(p));
			if ((fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0644)) < 0) {
				return fail("create", p);
			}
			for (size_t at = 0; at < size;) {
				size_t n = 1 + rnd() % 100000;
				int zero = 1;

				n = n > size - at ? size - at : n;
				for (size_t b = 0; b < n && zero; b++) {
					zero = data[at + b] == 0;
				}
				if (!zero && pwrite(fd, data + at, n, (off_t)at) != (ssize_t)n) {
					return fail("pwrite", p);
				}
				at += n;
			}
			if (ftruncate(fd, (off_t)size) != 0) {
				return fail("ftruncate", p);
			}
			close(fd);
			F[i].data = data;
			F[i].size = size;
		} else if (what < 30) {                                 /* write somewhere, or through a mapping */
			int o, fd;
			size_t at, len;

			if (!F[i].used || F[i].symlink) {
				continue;
			}
			o = owner_of(i);
			path_of(i, p, sizeof(p));
			if ((fd = open(p, O_RDWR)) < 0) {
				return fail("open", p);
			}
			if (rnd() % 3 == 0 && F[o].size > 0) {
				size_t len2 = F[o].size;
				uint8_t *m = mmap(NULL, len2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

				if (m == MAP_FAILED) {
					return fail("mmap", p);
				}
				for (int k = 0; k < 4; k++) {
					size_t a = rnd() % len2, l = 1 + rnd() % 9000;

					l = l > len2 - a ? len2 - a : l;
					for (size_t b = 0; b < l; b++) {
						F[o].data[a + b] = (uint8_t)rnd();
					}
					memcpy(m + a, F[o].data + a, l);
				}
				if (rnd() % 2) {
					msync(m, len2, MS_SYNC);
				}
				munmap(m, len2);
			} else {
				at = rnd() % (F[o].size + 50000);
				len = 1 + rnd() % 60000;
				if (at + len > MAXSZ * 2) {
					close(fd);
					continue;
				}
				if (at + len > F[o].size) {
					uint8_t *d = realloc(F[o].data, at + len + 1);

					memset(d + F[o].size, 0, at + len - F[o].size);
					share(o, d, at + len);
				}
				for (size_t b = 0; b < len; b++) {
					F[o].data[at + b] = (uint8_t)(rnd() >> 3);
				}
				if (pwrite(fd, F[o].data + at, len, (off_t)at) != (ssize_t)len) {
					return fail("pwrite", p);
				}
			}
			if (rnd() % 5 == 0) {
				rnd() % 2 ? fsync(fd) : fcntl(fd, F_FULLFSYNC);
			}
			close(fd);
		} else if (what < 37) {                                 /* truncate */
			int o;
			size_t size;

			if (!F[i].used || F[i].symlink) {
				continue;
			}
			o = owner_of(i);
			size = rnd() % 2 ? rnd() % (F[o].size + 1) : F[o].size + rnd() % 100000;
			path_of(i, p, sizeof(p));
			if (truncate(p, (off_t)size) != 0) {
				return fail("truncate", p);
			}
			{
				uint8_t *d = realloc(F[o].data, size + 1);

				if (size > F[o].size) {
					memset(d + F[o].size, 0, size - F[o].size);
				}
				share(o, d, size);
			}
		} else if (what < 45) {                                 /* rename, sometimes over another, or a swap */
			int t = (int)(rnd() % NF), nd = (int)(rnd() % ND);
			bool swap = rnd() % 4 == 0;

			if (!F[i].used) {
				continue;
			}
			path_of(i, p, sizeof(p));
			if (swap && F[t].used && t != i) {
				path_of(t, q, sizeof(q));
				if (renamex_np(p, q, RENAME_SWAP) != 0) {
					return fail("renamex_np swap", p);
				}
				{
					char nm[32];
					int dd = F[i].dir;

					strcpy(nm, F[i].name);
					strcpy(F[i].name, F[t].name);
					F[i].dir = F[t].dir;
					strcpy(F[t].name, nm);
					F[t].dir = dd;
				}
				continue;
			}
			if (F[t].used && t != i && !F[t].symlink && !F[i].symlink && rnd() % 2 && owner_of(t) != owner_of(i) &&
			    F[t].link < 0) {
				/* over T's name: T's file goes, unless another name holds it */
				int holder = -1;

				for (int k = 0; k < NF; k++) {
					if (F[k].used && F[k].link == t) {
						holder = k;
					}
				}
				if (holder >= 0) {
					continue;
				}
				path_of(t, q, sizeof(q));
				if (rename(p, q) != 0) {
					return fail("rename over", p);
				}
				F[i].dir = F[t].dir;
				strcpy(F[i].name, F[t].name);
				if (F[t].link < 0) {
					free(F[t].data);
					for (int x = 0; x < F[t].nx; x++) {
						free(F[t].xv[x]);
					}
				}
				F[t].used = 0;
				continue;
			}
			F[i].dir = nd;
			snprintf(F[i].name, sizeof(F[i].name), "r%d", counter++);
			path_of(i, q, sizeof(q));
			if (rename(p, q) != 0) {
				return fail("rename", p);
			}
		} else if (what < 52) {                                 /* link */
			int n = -1;

			if (!F[i].used || F[i].symlink || F[i].link >= 0) {
				continue;
			}
			for (int k = 0; k < NF; k++) {
				if (!F[k].used) {
					n = k;
					break;
				}
			}
			if (n < 0) {
				continue;
			}
			memset(&F[n], 0, sizeof(F[n]));
			F[n].used = 1;
			F[n].link = i;
			F[n].dir = (int)(rnd() % ND);
			snprintf(F[n].name, sizeof(F[n].name), "l%d", counter++);
			F[n].data = F[i].data;
			F[n].size = F[i].size;
			path_of(i, p, sizeof(p));
			path_of(n, q, sizeof(q));
			if (link(p, q) != 0) {
				return fail("link", q);
			}
		} else if (what < 62) {                                 /* remove a name (open, sometimes: read through it after) */
			int fd = -1, holder = -1;

			if (!F[i].used) {
				continue;
			}
			for (int k = 0; k < NF; k++) {
				if (F[k].used && F[k].link == i) {
					holder = k;
				}
			}
			if (holder >= 0) {
				continue;       /* (its links keep the model's data: remove them first) */
			}
			path_of(i, p, sizeof(p));
			if (!F[i].symlink && rnd() % 3 == 0) {
				fd = open(p, O_RDONLY);
			}
			if (unlink(p) != 0) {
				return fail("unlink", p);
			}
			if (fd >= 0) {
				int o = owner_of(i);
				uint8_t *got = malloc(F[o].size + 1);
				ssize_t n = pread(fd, got, F[o].size + 1, 0);

				if (F[i].link < 0 && (n != (ssize_t)F[o].size || memcmp(got, F[o].data, F[o].size) != 0)) {
					printf("DIFF: %s read through its descriptor after unlink: %zd of %zu\n", p, n, F[o].size);
					bad++;
				}
				free(got);
				close(fd);
			}
			if (F[i].link < 0 && !F[i].symlink) {
				free(F[i].data);
				for (int x = 0; x < F[i].nx; x++) {
					free(F[i].xv[x]);
				}
			}
			F[i].used = 0;
		} else if (what < 66) {                                 /* a symbolic link */
			if (F[i].used) {
				continue;
			}
			memset(&F[i], 0, sizeof(F[i]));
			F[i].used = 1;
			F[i].link = -1;
			F[i].symlink = 1;
			F[i].dir = (int)(rnd() % ND);
			snprintf(F[i].name, sizeof(F[i].name), "s%d", counter++);
			snprintf(F[i].target, sizeof(F[i].target), "../d%u/x%u", rnd() % ND, rnd());
			path_of(i, p, sizeof(p));
			if (symlink(F[i].target, p) != 0) {
				return fail("symlink", p);
			}
		} else if (what < 80) {                                 /* an extended attribute */
			int o, x;
			char xn[16];

			if (!F[i].used || F[i].symlink) {
				continue;
			}
			o = owner_of(i);
			snprintf(xn, sizeof(xn), "user.a%u", rnd() % 4);
			for (x = 0; x < F[o].nx && strcmp(F[o].xn[x], xn) != 0; x++) {
			}
			path_of(i, p, sizeof(p));
			if (rnd() % 4 == 0 && x < F[o].nx) {
				if (removexattr(p, xn, 0) != 0) {
					return fail("removexattr", p);
				}
				free(F[o].xv[x]);
				F[o].nx--;
				memmove(&F[o].xn[x], &F[o].xn[x + 1], (size_t)(F[o].nx - x) * sizeof(F[o].xn[0]));
				memmove(&F[o].xv[x], &F[o].xv[x + 1], (size_t)(F[o].nx - x) * sizeof(F[o].xv[0]));
				memmove(&F[o].xl[x], &F[o].xl[x + 1], (size_t)(F[o].nx - x) * sizeof(F[o].xl[0]));
				continue;
			}
			if (x == F[o].nx) {
				if (x == 3) {
					continue;
				}
				F[o].nx++;
				F[o].xv[x] = NULL;
			}
			strcpy(F[o].xn[x], xn);
			free(F[o].xv[x]);
			F[o].xl[x] = rnd() % 3 == 0 ? 4000 + rnd() % 60000 : rnd() % 500;
			F[o].xv[x] = malloc(F[o].xl[x] + 1);
			for (size_t b = 0; b < F[o].xl[x]; b++) {
				F[o].xv[x][b] = (uint8_t)rnd();
			}
			if (setxattr(p, xn, F[o].xv[x], F[o].xl[x], 0, 0) != 0) {
				return fail("setxattr", p);
			}
		} else if (what < 86) {                                 /* a clone */
			int n = -1, o;

			if (!F[i].used || F[i].symlink) {
				continue;
			}
			for (int k = 0; k < NF; k++) {
				if (!F[k].used) {
					n = k;
					break;
				}
			}
			if (n < 0) {
				continue;
			}
			o = owner_of(i);
			path_of(i, p, sizeof(p));
			memset(&F[n], 0, sizeof(F[n]));
			F[n].used = 1;
			F[n].link = -1;
			F[n].dir = (int)(rnd() % ND);
			snprintf(F[n].name, sizeof(F[n].name), "c%d", counter++);
			path_of(n, q, sizeof(q));
			if (clonefile(p, q, 0) != 0) {
				return fail("clonefile", q);
			}
			F[n].size = F[o].size;
			F[n].data = malloc(F[o].size + 1);
			memcpy(F[n].data, F[o].data, F[o].size);
			F[n].nx = F[o].nx;
			for (int x = 0; x < F[o].nx; x++) {
				strcpy(F[n].xn[x], F[o].xn[x]);
				F[n].xl[x] = F[o].xl[x];
				F[n].xv[x] = malloc(F[o].xl[x] + 1);
				memcpy(F[n].xv[x], F[o].xv[x], F[o].xl[x]);
			}
		} else if (what < 88) {                                 /* a directory, made and removed */
			snprintf(p, sizeof(p), "%s/t/d%u/sub%d", root, rnd() % ND, counter++);
			if (mkdir(p, 0700) != 0 || rmdir(p) != 0) {
				return fail("mkdir/rmdir", p);
			}
		} else if (what < 91) {                                 /* everything to the flash */
			sync();
		} else if (op % 97 == 0) {
			bad += verify_all("during");
		}
	}
	bad += verify_all("after the operations");
	speed();
	if (unmount(root, 0) != 0) {
		return fail("unmount", root);
	}
	if (do_mount() != 0) {
		return 1;
	}
	bad += verify_all("after unmount and mount again");
	if (unmount(root, 0) != 0) {
		return fail("unmount", root);
	}
	printf("apfsrw_test: %d operations, seed %u: %s\n", ops, argc > 3 ? (uint32_t)atoi(argv[3]) : 1,
	    bad ? "DIFFERENCES" : "all the same");
	return bad ? 1 : 0;
}

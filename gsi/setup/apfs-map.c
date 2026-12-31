/*
 * apfs-map IMAGE: every regular file of an APFS image's first volume and where its bytes lie in the image, a line each:
 *
 *   PATH <tab> SIZE <tab> KIND <tab> LENGTH <tab> OFFSET:LENGTH[,OFFSET:LENGTH...]
 *
 * SIZE is what a reader of the file sees. KIND is 0 for a file kept as it is, or its decmpfs type; LENGTH and the places are
 * those of its stream: the file, its resource fork, or (the odd types) the attribute itself, header and all. An offset of 0
 * is a hole. recipe.py makes the phone's recipe with it; the reading is the kernel's own (bsd/miscfs/apfs).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "apfs_format.h"
#include "apfs_lib.h"

static int fd;
static struct apfs_nx nx;
static struct apfs_vol vol;

static int
dev_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	return pread(fd, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static void
die(const char *what, const char *path, int error)
{
	fprintf(stderr, "apfs-map: %s: %s: %s\n", path, what, strerror(error));
	exit(1);
}

struct entry {
	char    *name;
	uint64_t id;
	uint8_t  type;
};
struct list {
	struct entry *e;
	size_t        n, room;
};

static int
each(void *ctx, const char *name, size_t len, uint64_t id, uint8_t type)
{
	struct list *l = ctx;

	if (l->n == l->room) {
		l->room = l->room ? 2 * l->room : 16;
		l->e = realloc(l->e, l->room * sizeof(*l->e));
	}
	l->e[l->n++] = (struct entry){ strndup(name, len), id, type };
	return 0;
}

static void
stream(const char *path, uint64_t id, uint64_t size)
{
	const char *sep = "";

	for (uint64_t at = 0; at < size;) {
		struct apfs_extent x;
		int error = apfs_extent_at(&vol, id, at, &x);
		uint64_t n;

		if (error || x.logical > at || x.logical + x.length <= at)
			die("its extents", path, error ? error : EINVAL);
		n = x.logical + x.length - at;
		if (n > size - at)
			n = size - at;
		printf("%s%llu:%llu", sep, (unsigned long long)(x.phys ? x.phys * nx.block_size + (at - x.logical) : 0),
		    (unsigned long long)n);
		at += n;
		sep = ",";
	}
}

/* where in the image an attribute's embedded value is: in the block its record was read from */
static void
attribute(const char *path, uint64_t id)
{
	uint8_t value[8192], block[65536];
	struct apfs_cursor cur;
	struct apfs_rec rec;
	struct apfs_xattr xa;
	size_t n = 0;
	int error = apfs_xattr_read(&vol, id, "com.apple.decmpfs", value, sizeof(value), &n);

	if (error || (error = apfs_seek(&vol.tree, id, APFS_TYPE_XATTR, &cur)))
		die("its attribute", path, error);
	if (apfs_xattr_lookup(&vol, id, "com.apple.decmpfs", &xa) == 0 && (xa.flags & APFS_XATTR_DATA_STREAM)) {
		printf("%llu\t", (unsigned long long)xa.stream_size);
		stream(path, xa.stream_id, xa.stream_size);
		return;
	}
	while (apfs_cursor_next(&cur, &rec) == 0 && rec.obj_id == id && rec.type == APFS_TYPE_XATTR) {
		uint64_t at = cur.node[cur.depth] * nx.block_size;
		uint8_t *found;

		if (dev_read(NULL, at, block, nx.block_size) || !(found = memmem(block, nx.block_size, value, n)))
			continue;
		printf("%zu\t%llu:%zu", n, (unsigned long long)(at + (uint64_t)(found - block)), n);
		return;
	}
	die("its attribute is not found in the image", path, ENOENT);
}

static void
walk(uint64_t dir, const char *path)
{
	struct list l = { 0 };
	int error = apfs_readdir(&vol, dir, each, &l);

	if (error)
		die("reading the directory", path, error);
	for (size_t i = 0; i < l.n; i++) {
		char full[4096];

		snprintf(full, sizeof(full), "%s%s%s", path, *path ? "/" : "", l.e[i].name);
		if (l.e[i].type == 4) {
			walk(l.e[i].id, full);
		} else if (l.e[i].type == 8) {
			struct apfs_inode ino;
			struct apfs_xattr xa;
			uint64_t size = 0;
			uint8_t head[16];
			size_t n;

			if ((error = apfs_inode_get(&vol, l.e[i].id, &ino)) || (error = apfs_inode_size(&vol, &ino, &size)))
				die("its inode", full, error);
			printf("%s\t%llu\t", full, (unsigned long long)size);
			if (!(ino.bsd_flags & 0x20)) {
				printf("0\t%llu\t", (unsigned long long)size);
				stream(full, ino.private_id, size);
			} else {
				if ((error = apfs_xattr_read(&vol, ino.obj_id, "com.apple.decmpfs", head, sizeof(head), &n)) || n < 16)
					die("its attribute", full, error);
				printf("%u\t", head[4]);
				if (head[4] & 1) {
					attribute(full, ino.obj_id);
				} else {
					if ((error = apfs_xattr_lookup(&vol, ino.obj_id, "com.apple.ResourceFork", &xa)))
						die("its resource fork", full, error);
					printf("%llu\t", (unsigned long long)xa.stream_size);
					stream(full, xa.stream_id, xa.stream_size);
				}
			}
			putchar('\n');
		}
		free(l.e[i].name);
	}
	free(l.e);
}

int
main(int argc, char **argv)
{
	struct apfs_dev dev = { .read = dev_read };
	int error;

	if (argc != 2 || (fd = open(argv[1], O_RDONLY)) < 0)
		die("apfs-map IMAGE", argc == 2 ? argv[1] : "", argc == 2 ? errno : EINVAL);
	if ((error = apfs_nx_open(&nx, &dev)) || (error = apfs_vol_open(&nx, 0, &vol)))
		die("opening the volume", argv[1], error);
	fprintf(stderr, "apfs-map: %s: volume \"%s\", %llu files\n", argv[1], vol.name, (unsigned long long)vol.num_files);
	walk(2, "");
	return 0;
}

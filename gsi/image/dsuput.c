/*
 * Darwin GSI: the GSI into DSU's place, on a phone whose /data DSU does not take (Documentation/gsi-internals.md, "The
 * GSI").
 *
 * gsid installs a GSI only where /data sits on device-mapper (metadata encryption, mandatory since Android 11): it
 * writes the image through a dm-linear device laid over the image file's blocks while /data is mounted, and the
 * kernel lets a mounted partition be opened for that only from under another device-mapper device. A ROM that mounts
 * /data straight from its partition gets "Cannot map image: /data must be mounted on top of device-mapper".
 *
 * Booting a DSU needs no such mapping while /data is mounted: first-stage init maps the images, from what /metadata
 * says, before /data is mounted at all. So this writes what gsid would have written, through the file system instead
 * of a mapped device -- on a /data that is not encrypted the two are the same bytes:
 *
 *   /data/gsi/dsu/NAME.img               the list of the image's pieces (one)
 *   /data/gsi/dsu/NAME.img.0000          the image: allocated (pinned first on f2fs, so that its blocks never move)
 *   /metadata/gsi/dsu/dsu/lp_metadata    where on userdata its blocks are, in liblp's image-file format
 *   /metadata/gsi/dsu/dsu/install_dir    /data/gsi/dsu/
 *   /metadata/gsi/dsu/dsu/complete       OK
 *   /metadata/gsi/dsu/active             dsu
 *   /metadata/gsi/dsu/one_shot_boot      booted once: the reboot after it is the phone's own system again
 *   /metadata/gsi/dsu/install_status     0, written last: what makes the next boot take the GSI
 *
 * NAME is system_gsi (the image) and userdata_gsi (zeros, which the GSI's init formats as its /data). Before it writes
 * /metadata it reads userdata itself where the extents say the images lie, and checks that it holds what was written.
 * gsi_tool wipe, DSU Sideloader or dsuput -r remove it all; dsuput -e boots it once more, after checking that its
 * files still lie where lp_metadata says (as gsid checks before it maps them).
 *
 * dsuput -p PATCH makes an installed image -- dsuput's or gsid's, DSU Sideloader's -- the next one without sending it
 * whole: PATCH (gsi/image/mkpatch.py) has the 4 MiB pieces in which the two differ, with the SHA-256 of each as it is
 * in either. They are written where first-stage init reads them, on the block device lp_metadata names, at the
 * extents it gives: where /data is metadata-encrypted that is not what the file shows through /data (gsid writes the
 * image in the clear beneath the encryption), where it is not, the two are the same. Each piece is read there first,
 * all of them before any is written, and only if every one holds its old bytes (or its new ones, written already) is
 * anything written; then each is read back. If the blocks do not hold them but the file does (a phone that maps the
 * image through its encryption), the file is what is written.
 *
 * dsuput -g USERDATA_MB makes the GSI's userdata that big where it is, its data kept: the room iOS has (the GSI's
 * start.sh makes the data volume's file as big as the room its /data has, and the kernel grows the APFS container in
 * it to the file). Only an image dsuput installed (lp_metadata with userdata as its one block device, /data straight
 * on it). Before anything changes: the images' files where lp_metadata says, the file system the GSI made in it
 * f2fs unmounted cleanly (its newest checkpoint an unmount's: data written since one and fsync'd is found again only
 * by the kernel's next mount, which resize.f2fs does not keep) and whole to fsck.f2fs --dry-run, or ext4 checked and
 * mended by e2fsck -f -y, and /data's room for it. Then the file is allocated further (pinned as it was), what is
 * added is written with zeros and read back as zeros from userdata where its new extents are (the blocks it had must
 * be where they were), lp_metadata is replaced whole by one with the new extents (written beside it and renamed: the
 * old or the new, never half of one), and resize.f2fs (resize2fs) grows the file system to the file, fsck.f2fs
 * --dry-run (e2fsck -f -n) checking it after. Until lp_metadata is replaced the GSI boots with userdata as it was;
 * from then on with it the new size, its file system the old size until resized, and dsuput -g once more with the
 * same size finishes that part. The resizer rewrites the file system's own blocks in place: adb's session ending
 * does not stop it, the phone's power going may leave it damaged, so a copy of
 * userdata_gsi.img.0000 first is wise when iOS's data matters.
 *
 *   dsuput [-u USERDATA_MB] IMAGE       4096 MB of userdata if not given
 *   dsuput [-u USERDATA_MB] - SIZE      the image on standard input, SIZE bytes
 *   dsuput -e
 *   dsuput -r
 *   dsuput -p PATCH
 *   dsuput -g USERDATA_MB
 *
 * It prints the image's SHA-256, to compare with the file it was sent from.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#ifndef F2FS_SUPER_MAGIC
#define F2FS_SUPER_MAGIC 0xF2F52010
#endif
#ifndef EXT4_SUPER_MAGIC
#define EXT4_SUPER_MAGIC 0xEF53
#endif
#define F2FS_IOC_SET_PIN_FILE _IOW(0xf5, 13, uint32_t)
#define F2FS_IOC_GET_PIN_FILE _IOR(0xf5, 14, uint32_t)

#define DATA_DIR "/data/gsi/dsu/"
#define META "/metadata/gsi/dsu/"
#define SLOT META "dsu/"
#define USERDATA "/dev/block/by-name/userdata"
#define CHUNK (4u << 20)
#ifndef USERDATA_LEAST
#define USERDATA_LEAST 1024u            /* MB: the least -u and -g take (workbench/dsuput_test.c: less) */
#endif
#define USERDATA_MOST (1u << 30)

/* liblp's format (system/core/fs_mgr/liblp/include/liblp/metadata_format.h), version 10.0 as libfiemap writes it */
#define LP_GEOMETRY_MAGIC 0x616c4467u
#define LP_GEOMETRY_SIZE 4096u
#define LP_HEADER_MAGIC 0x414C5030u
#define LP_RESERVED 4096u
#define LP_METADATA_MAX (256u << 10) /* libfiemap's kMaxMetadataSize */
#define LP_ATTR_READONLY 1u

struct lp_geometry {
	uint32_t magic, struct_size;
	uint8_t checksum[32];
	uint32_t metadata_max_size, metadata_slot_count, logical_block_size;
} __attribute__((packed));
struct lp_table {
	uint32_t offset, num_entries, entry_size;
} __attribute__((packed));
struct lp_header {
	uint32_t magic;
	uint16_t major_version, minor_version;
	uint32_t header_size;
	uint8_t header_checksum[32];
	uint32_t tables_size;
	uint8_t tables_checksum[32];
	struct lp_table partitions, extents, groups, block_devices;
} __attribute__((packed));
struct lp_partition {
	char name[36];
	uint32_t attributes, first_extent_index, num_extents, group_index;
} __attribute__((packed));
struct lp_extent {
	uint64_t num_sectors;
	uint32_t target_type;
	uint64_t target_data;
	uint32_t target_source;
} __attribute__((packed));
struct lp_group {
	char name[36];
	uint32_t flags;
	uint64_t maximum_size;
} __attribute__((packed));
struct lp_block_device {
	uint64_t first_logical_sector;
	uint32_t alignment, alignment_offset;
	uint64_t size;
	char partition_name[36];
	uint32_t flags;
} __attribute__((packed));
_Static_assert(sizeof(struct lp_geometry) == 52 && sizeof(struct lp_header) == 128, "liblp layout");
_Static_assert(sizeof(struct lp_partition) == 52 && sizeof(struct lp_extent) == 24, "liblp layout");
_Static_assert(sizeof(struct lp_group) == 48 && sizeof(struct lp_block_device) == 64, "liblp layout");

/* SHA-256 (FIPS 180-4) */
struct sha256 {
	uint32_t h[8];
	uint64_t bytes;
	uint8_t buf[64];
	size_t fill;
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void
sha256_block(struct sha256 *s, const uint8_t *p)
{
	uint32_t w[64], v[8];

	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	memcpy(v, s->h, sizeof(v));
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) +
		    sha256_k[i] + w[i];
		uint32_t t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
		memmove(v + 1, v, 7 * sizeof(v[0]));
		v[4] += t1;
		v[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) {
		s->h[i] += v[i];
	}
}

static void
sha256_init(struct sha256 *s)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};
	memcpy(s->h, iv, sizeof(iv));
	s->bytes = 0;
	s->fill = 0;
}

static void
sha256_update(struct sha256 *s, const void *data, size_t n)
{
	const uint8_t *p = data;

	s->bytes += n;
	if (s->fill) {
		size_t k = 64 - s->fill < n ? 64 - s->fill : n;
		memcpy(s->buf + s->fill, p, k);
		s->fill += k;
		p += k;
		n -= k;
		if (s->fill < 64) {
			return;
		}
		sha256_block(s, s->buf);
		s->fill = 0;
	}
	for (; n >= 64; p += 64, n -= 64) {
		sha256_block(s, p);
	}
	memcpy(s->buf, p, n);
	s->fill = n;
}

static void
sha256_final(struct sha256 *s, uint8_t out[32])
{
	uint64_t bits = s->bytes * 8;
	uint8_t pad[72] = { 0x80 };
	size_t n = (s->fill < 56 ? 56 : 120) - s->fill;

	for (int i = 0; i < 8; i++) {
		pad[n + i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha256_update(s, pad, n + 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(s->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)s->h[i];
	}
}

static void
sha256(const void *data, size_t n, uint8_t out[32])
{
	struct sha256 s;

	sha256_init(&s);
	sha256_update(&s, data, n);
	sha256_final(&s, out);
}

/* what an install has made, removed again if it fails */
static char made[16][128];
static int nmade, tracking;

static void __attribute__((noreturn, format(printf, 2, 3)))
fail(int err, const char *fmt, ...)
{
	va_list ap;

	fputs("\ndsuput: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (err) {
		fprintf(stderr, ": %s", strerror(err));
	}
	fputc('\n', stderr);
	if (nmade) {
		while (nmade > 0) {
			unlink(made[--nmade]);
		}
		sync();
		fputs("dsuput: what it had written is removed\n", stderr);
	}
	exit(1);
}
#define die(...) fail(0, __VA_ARGS__)
#define pdie(...) fail(errno, __VA_ARGS__)

/* a number of the command line's, digits alone (strtoull takes "-1" too, for the largest there is); 0 if it is none */
static uint64_t
number(const char *text)
{
	char *end;
	unsigned long long n;

	errno = 0;
	n = strtoull(text, &end, 10);
	return text[0] >= '0' && text[0] <= '9' && *end == 0 && errno == 0 ? n : 0;
}

/* killed mid-way (adb's session gone, ^C): what it had written goes, as on a failure */
static void
on_signal(int sig)
{
	static const char undone[] = "\ndsuput: stopped by a signal: what it had written is removed\n";
	static const char stopped[] = "\ndsuput: stopped by a signal: the same command again goes on from there\n";
	const char *const said = tracking ? undone : stopped;

	while (nmade > 0) {
		unlink(made[--nmade]);
	}
	if (write(2, said, strlen(said)) < 0) {
		sig = 0;
	}
	_exit(128 + sig);
}

static void
track(const char *path)
{
	if (!tracking) {
		return;
	}
	if (nmade == (int)(sizeof(made) / sizeof(made[0]))) {
		die("too many files");
	}
	snprintf(made[nmade++], sizeof(made[0]), "%s", path);
}

static void
write_file(const char *path, const void *data, size_t n, mode_t mode)
{
	track(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) {
		pdie("%s", path);
	}
	for (const char *p = data; n > 0;) {
		ssize_t k = write(fd, p, n);
		if (k <= 0) {
			pdie("%s", path);
		}
		p += k;
		n -= (size_t)k;
	}
	if (fsync(fd) != 0 || close(fd) != 0) {
		pdie("%s", path);
	}
}

static size_t
read_full(int fd, uint8_t *buf, size_t n)
{
	size_t got = 0;

	while (got < n) {
		ssize_t k = read(fd, buf + got, n - got);
		if (k < 0 && errno == EINTR) {
			continue;
		}
		if (k < 0) {
			pdie("reading the image");
		}
		if (k == 0) {
			break;
		}
		got += (size_t)k;
	}
	return got;
}

static void
pwrite_full(int fd, const uint8_t *buf, size_t n, uint64_t off, const char *what)
{
	while (n > 0) {
		ssize_t k = pwrite(fd, buf, n, (off_t)off);
		if (k <= 0) {
			pdie("%s: writing at %llu", what, (unsigned long long)off);
		}
		buf += k;
		n -= (size_t)k;
		off += (uint64_t)k;
	}
}

static void
pread_full(int fd, uint8_t *buf, size_t n, uint64_t off, const char *what)
{
	while (n > 0) {
		ssize_t k = pread(fd, buf, n, (off_t)off);
		if (k <= 0) {
			if (k == 0) {
				errno = EIO;
			}
			pdie("%s: reading at %llu", what, (unsigned long long)off);
		}
		buf += k;
		n -= (size_t)k;
		off += (uint64_t)k;
	}
}

static void
progress(const char *what, const char *name, uint64_t done, uint64_t all)
{
	static int last = -1;
	int pct = (int)(done * 100 / all);

	if (pct != last || done == all) {
		fprintf(stderr, "\rdsuput: %s %s: %3d%%", what, name, pct);
		if (done == all) {
			fputc('\n', stderr);
		}
		last = done == all ? -1 : pct;
	}
}

struct ext {
	uint64_t logical, physical, length;
};

struct image {
	const char *name;
	uint64_t size;
	uint32_t attributes;
	char piece[96], list[96];
	struct ext *ext;
	size_t next;
	uint8_t digest[32];
};

struct device {
	uint64_t size;
	uint32_t alignment, alignment_offset, logical_block_size;
};

/* the file's extents, as libfiemap takes them: no flag that leaves its blocks unsure, no hole, whole blocks, merged */
#define BAD_EXTENT (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_ENCODED | \
	FIEMAP_EXTENT_DATA_ENCRYPTED | FIEMAP_EXTENT_NOT_ALIGNED | FIEMAP_EXTENT_DATA_INLINE | \
	FIEMAP_EXTENT_DATA_TAIL | FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_SHARED)

static void
extents(int fd, struct image *im, uint32_t block)
{
	enum { BATCH = 512 };
	struct fiemap *fm = malloc(sizeof(*fm) + BATCH * sizeof(struct fiemap_extent));
	size_t cap = 0;
	uint64_t at = 0;
	int last = 0;

	im->next = 0;
	while (!last && at < im->size) {
		memset(fm, 0, sizeof(*fm));
		fm->fm_start = at;
		fm->fm_length = FIEMAP_MAX_OFFSET - at;
		fm->fm_flags = FIEMAP_FLAG_SYNC;
		fm->fm_extent_count = BATCH;
		if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0) {
			pdie("%s: FIEMAP", im->piece);
		}
		if (fm->fm_mapped_extents == 0) {
			break;
		}
		for (uint32_t i = 0; i < fm->fm_mapped_extents; i++) {
			const struct fiemap_extent *e = &fm->fm_extents[i];

			if (e->fe_flags & BAD_EXTENT) {
				die("%s: the extent at %llu has flags %#x, not to be mapped", im->piece,
				    (unsigned long long)e->fe_logical, e->fe_flags);
			}
			if (e->fe_logical != at) {
				die("%s: a hole at %llu", im->piece, (unsigned long long)at);
			}
			if ((e->fe_physical | e->fe_length) % block != 0) {
				die("%s: the extent at %llu is not of whole %u-byte blocks", im->piece,
				    (unsigned long long)e->fe_logical, block);
			}
			struct ext *p = im->next ? &im->ext[im->next - 1] : NULL;
			if (p != NULL && p->physical + p->length == e->fe_physical) {
				p->length += e->fe_length;
			} else {
				if (im->next == cap) {
					cap = cap ? 2 * cap : 64;
					im->ext = realloc(im->ext, cap * sizeof(*im->ext));
				}
				im->ext[im->next++] = (struct ext){ e->fe_logical, e->fe_physical, e->fe_length };
			}
			at = e->fe_logical + e->fe_length;
			last |= !!(e->fe_flags & FIEMAP_EXTENT_LAST);
		}
	}
	free(fm);
	if (at < im->size) {
		die("%s: its extents hold %llu bytes of %llu", im->piece, (unsigned long long)at,
		    (unsigned long long)im->size);
	}
}

/* what first-stage init maps: userdata where the extents say, which must be what was written */
static void
check_raw(int raw, const struct image *im, uint8_t *buf)
{
	struct sha256 s;
	uint8_t d[32];
	uint64_t left = im->size;

	sha256_init(&s);
	for (size_t i = 0; i < im->next && left > 0; i++) {
		uint64_t at = im->ext[i].physical;
		uint64_t n = im->ext[i].length < left ? im->ext[i].length : left;

		while (n > 0) {
			size_t k = n < CHUNK ? (size_t)n : CHUNK;
			pread_full(raw, buf, k, at, USERDATA);
			sha256_update(&s, buf, k);
			at += k;
			n -= k;
			left -= k;
			progress("checking", im->name, im->size - left, im->size);
		}
	}
	sha256_final(&s, d);
	if (memcmp(d, im->digest, sizeof(d)) != 0) {
		die("%s: userdata does not hold, where its extents are, what was written into it", im->name);
	}
}

static void
put_image(struct image *im, int in, uint32_t fs_type, int raw, uint32_t block, uint8_t *buf)
{
	struct sha256 s;
	off_t got = -1;

	snprintf(im->list, sizeof(im->list), DATA_DIR "%s.img", im->name);
	snprintf(im->piece, sizeof(im->piece), DATA_DIR "%s.img.0000", im->name);
	unlink(im->list);
	unlink(im->piece);
	track(im->piece);
	int fd = open(im->piece, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0644);
	if (fd < 0) {
		pdie("%s", im->piece);
	}
	if (fs_type == F2FS_SUPER_MAGIC) {
		uint32_t one = 1;
		if (ioctl(fd, F2FS_IOC_SET_PIN_FILE, &one) != 0) {
			pdie("%s: pinning it (f2fs would move an unpinned file's blocks from under the GSI)", im->piece);
		}
	}
	/* f2fs can allocate a part and say EAGAIN: again, as long as it gets further */
	while (fallocate(fd, 0, 0, (off_t)im->size) != 0) {
		struct stat st;
		if (errno != EAGAIN || fstat(fd, &st) != 0 || st.st_size <= got) {
			pdie("%s: allocating %llu bytes", im->piece, (unsigned long long)im->size);
		}
		got = st.st_size;
	}
	if (fs_type == F2FS_SUPER_MAGIC) {
		int flags = 0;
		uint32_t moved = 1;
		if (ioctl(fd, FS_IOC_GETFLAGS, &flags) != 0 || !(flags & FS_NOCOW_FL) ||
		    ioctl(fd, F2FS_IOC_GET_PIN_FILE, &moved) != 0 || moved != 0) {
			die("%s: f2fs does not keep it pinned", im->piece);
		}
	}

	sha256_init(&s);
	if (in < 0) {
		memset(buf, 0, CHUNK);
	}
	for (uint64_t off = 0; off < im->size;) {
		size_t n = im->size - off < CHUNK ? (size_t)(im->size - off) : CHUNK;
		if (in >= 0 && read_full(in, buf, n) != n) {
			die("the image ends before its %llu bytes", (unsigned long long)im->size);
		}
		sha256_update(&s, buf, n);
		pwrite_full(fd, buf, n, off, im->piece);
		off += n;
		progress("writing", im->name, off, im->size);
	}
	if (in >= 0 && read_full(in, buf, 1) != 0) {
		die("the image is longer than %llu bytes", (unsigned long long)im->size);
	}
	if (fsync(fd) != 0) {
		pdie("%s", im->piece);
	}
	sha256_final(&s, im->digest);
	extents(fd, im, block);
	check_raw(raw, im, buf);
	close(fd);

	char line[64];
	int n = snprintf(line, sizeof(line), "%s.img.0000\n", im->name);
	write_file(im->list, line, (size_t)n, 0660);
}

/* path's bytes replaced whole: the new ones beside it first, renamed over it, so that a stop leaves the old or the new */
static void
replace_file(const char *path, const void *data, size_t n, mode_t mode)
{
	char tmp[160], dir[160];

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	write_file(tmp, data, n, mode);
	if (rename(tmp, path) != 0) {
		pdie("%s", path);
	}
	snprintf(dir, sizeof(dir), "%s", path);
	*strrchr(dir, '/') = 0;
	int d = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (d < 0 || fsync(d) != 0) {
		pdie("%s", dir);
	}
	close(d);
}

/* libfiemap's lp_metadata: one block device (userdata, named as first-stage init finds it), its group "default";
 * put writes it (write_file, or replace_file over the one there is) */
static size_t
lp_metadata(const char *path, const struct image *img, int nimg, const struct device *dev,
    void (*put)(const char *, const void *, size_t, mode_t))
{
	struct lp_partition parts[4] = { 0 };
	struct lp_group group = { .name = "default" };
	struct lp_block_device bdev = { .partition_name = "userdata" };
	struct lp_geometry g = { .magic = LP_GEOMETRY_MAGIC, .struct_size = sizeof(g) };
	struct lp_header h = { .magic = LP_HEADER_MAGIC, .major_version = 10, .header_size = sizeof(h) };
	size_t ne = 0, cap = 0;

	for (int i = 0; i < nimg; i++) {
		cap += img[i].next;
	}
	struct lp_extent *exts = calloc(cap ? cap : 1, sizeof(*exts));
	for (int i = 0; i < nimg; i++) {
		uint64_t need = img[i].size / 512;
		snprintf(parts[i].name, sizeof(parts[i].name), "%s", img[i].name);
		parts[i].attributes = img[i].attributes;
		parts[i].first_extent_index = (uint32_t)ne;
		for (size_t j = 0; j < img[i].next && need > 0; j++) {
			uint64_t n = img[i].ext[j].length / 512 < need ? img[i].ext[j].length / 512 : need;
			exts[ne++] = (struct lp_extent){ .num_sectors = n, .target_data = img[i].ext[j].physical / 512 };
			need -= n;
		}
		parts[i].num_extents = (uint32_t)(ne - parts[i].first_extent_index);
	}

	uint64_t reserved = LP_RESERVED + (uint64_t)(LP_GEOMETRY_SIZE + LP_METADATA_MAX) * 2;
	uint64_t align = dev->alignment ? dev->alignment : dev->logical_block_size;
	bdev.first_logical_sector = (reserved + align - 1) / align * align / 512;
	bdev.alignment = dev->alignment;
	bdev.alignment_offset = dev->alignment_offset;
	bdev.size = dev->size;

	size_t tp = (size_t)nimg * sizeof(parts[0]), te = ne * sizeof(*exts), tg = sizeof(group), tb = sizeof(bdev);
	size_t tables = tp + te + tg + tb;
	if (sizeof(h) + tables > LP_METADATA_MAX) {
		die("the images lie in %zu pieces, too many for lp_metadata", ne);
	}
	uint8_t *blob = calloc(1, LP_GEOMETRY_SIZE + sizeof(h) + tables);
	uint8_t *t = blob + LP_GEOMETRY_SIZE + sizeof(h);
	memcpy(t, parts, tp);
	memcpy(t + tp, exts, te);
	memcpy(t + tp + te, &group, tg);
	memcpy(t + tp + te + tg, &bdev, tb);

	g.metadata_max_size = LP_METADATA_MAX;
	g.metadata_slot_count = 1;
	g.logical_block_size = dev->logical_block_size;
	sha256(&g, sizeof(g), g.checksum);
	memcpy(blob, &g, sizeof(g));

	h.partitions = (struct lp_table){ 0, (uint32_t)nimg, sizeof(parts[0]) };
	h.extents = (struct lp_table){ (uint32_t)tp, (uint32_t)ne, sizeof(*exts) };
	h.groups = (struct lp_table){ (uint32_t)(tp + te), 1, sizeof(group) };
	h.block_devices = (struct lp_table){ (uint32_t)(tp + te + tg), 1, sizeof(bdev) };
	h.tables_size = (uint32_t)tables;
	sha256(t, tables, h.tables_checksum);
	sha256(&h, sizeof(h), h.header_checksum);
	memcpy(blob + LP_GEOMETRY_SIZE, &h, sizeof(h));

	put(path, blob, LP_GEOMETRY_SIZE + sizeof(h) + tables, 0644);
	free(blob);
	free(exts);
	return ne;
}

static void
restorecon(void)
{
	pid_t pid = fork();
	int status;

	if (pid == 0) {
		execl("/system/bin/restorecon", "restorecon", "-R", "/metadata/gsi", "/data/gsi", (char *)NULL);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fputs("dsuput: restorecon -R /metadata/gsi /data/gsi failed; the files may keep wrong SELinux labels\n", stderr);
	}
}

/* whether name is an image of DSU's or a piece of one: X_gsi.img, X_gsi.img.NNNN */
static int
image_name(const char *name)
{
	const char *p = strstr(name, "_gsi.img");

	if (p == NULL) {
		return 0;
	}
	p += strlen("_gsi.img");
	return *p == 0 || (*p == '.' && p[1] != 0 && strspn(p + 1, "0123456789") == strlen(p + 1));
}

static const char *slot_dir(char *buf, size_t n);

static int
remove_all(void)
{
	/* install_status first: from then on no boot takes what is left */
	static const char *const files[] = {
		META "install_status", META "one_shot_boot", META "active", META "lp_names",
		SLOT "lp_metadata", SLOT "install_dir", SLOT "complete",
	};
	char dir[96], path[96 + 256];
	int bad = 0;

	/* (where the images are, asked before install_dir, which says it, is gone: gsid has them in a directory of the
	 * slot's, as many as the GSI has partitions, each in as many pieces as the file system wants) */
	slot_dir(dir, sizeof(dir));

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (unlink(files[i]) != 0 && errno != ENOENT) {
			fprintf(stderr, "dsuput: %s: %s\n", files[i], strerror(errno));
			bad = 1;
		}
	}
	DIR *d = opendir(dir);
	for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
		if (!image_name(e->d_name)) {
			continue;
		}
		snprintf(path, sizeof(path), "%s%s", dir, e->d_name);
		if (unlink(path) != 0) {
			fprintf(stderr, "dsuput: %s: %s\n", path, strerror(errno));
			bad = 1;
		}
	}
	if (d != NULL) {
		closedir(d);
	}
	sync();
	if (!bad) {
		fputs("dsuput: removed\n", stderr);
	}
	return bad;
}

/* whether a table of lp_metadata's is of entries of that size, all of them within the tables */
static int
lp_table_fits(const struct lp_table *t, size_t entry, uint32_t tables)
{
	return t->entry_size == entry && t->offset <= tables && t->num_entries <= (tables - t->offset) / entry;
}

/* lp_metadata as it is now, dsuput's or libfiemap's, whole by its checksums: its tables (after the geometry and the
 * header in blob, which has room for the largest); "to" is what for */
static const uint8_t *
lp_read(uint8_t *blob, struct lp_header *h, const char *to)
{
	int fd = open(SLOT "lp_metadata", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	uint8_t d[32];

	if (fd < 0) {
		die("%s: nothing installed to %s", SLOT "lp_metadata", to);
	}
	n = read_full(fd, blob, LP_GEOMETRY_SIZE + LP_METADATA_MAX);
	close(fd);
	if (n < LP_GEOMETRY_SIZE + sizeof(*h)) {
		die("%s: only %zu bytes of it are there", SLOT "lp_metadata", n);
	}
	memcpy(h, blob + LP_GEOMETRY_SIZE, sizeof(*h));
	if (h->magic != LP_HEADER_MAGIC || h->major_version != 10 || h->header_size < sizeof(*h) ||
	    h->header_size > n - LP_GEOMETRY_SIZE || h->tables_size > n - LP_GEOMETRY_SIZE - h->header_size ||
	    !lp_table_fits(&h->partitions, sizeof(struct lp_partition), h->tables_size) ||
	    !lp_table_fits(&h->extents, sizeof(struct lp_extent), h->tables_size) ||
	    !lp_table_fits(&h->block_devices, sizeof(struct lp_block_device), h->tables_size)) {
		die("%s: not lp_metadata as dsuput or libfiemap writes it", SLOT "lp_metadata");
	}
	/* (the header's own checksum is of the header with zeros in its place) */
	uint8_t *const own = blob + LP_GEOMETRY_SIZE + offsetof(struct lp_header, header_checksum);
	const uint8_t *const t = blob + LP_GEOMETRY_SIZE + h->header_size;
	memset(own, 0, sizeof(h->header_checksum));
	sha256(blob + LP_GEOMETRY_SIZE, h->header_size, d);
	memcpy(own, h->header_checksum, sizeof(h->header_checksum));
	if (memcmp(d, h->header_checksum, sizeof(d)) != 0) {
		die("%s: damaged (its header is not what its checksum says)", SLOT "lp_metadata");
	}
	sha256(t, h->tables_size, d);
	if (memcmp(d, h->tables_checksum, sizeof(d)) != 0) {
		die("%s: damaged (its tables are not what their checksum says)", SLOT "lp_metadata");
	}
	for (uint32_t i = 0; i < h->partitions.num_entries; i++) {
		struct lp_partition p;
		memcpy(&p, t + h->partitions.offset + i * sizeof(p), sizeof(p));
		if (p.first_extent_index > h->extents.num_entries ||
		    p.num_extents > h->extents.num_entries - p.first_extent_index) {
			die("%s: its partition %u has extents that are not in it", SLOT "lp_metadata", i);
		}
	}
	return t;
}

/* lp_metadata's partition i: its image file's extents (FIEMAP), which must be where lp_metadata says -- as gsid checks
 * before it maps them; im->name is name, im->size what lp_metadata maps */
static void
lp_image(const uint8_t *t, const struct lp_header *h, uint32_t i, struct image *im, char name[36])
{
	struct lp_partition p;
	char dir[96];

	memcpy(&p, t + h->partitions.offset + i * sizeof(p), sizeof(p));
	memcpy(name, p.name, sizeof(p.name));
	name[sizeof(p.name) - 1] = 0;
	memset(im, 0, sizeof(*im));
	im->name = name;
	im->attributes = p.attributes;
	for (uint32_t j = 0; j < p.num_extents; j++) {
		struct lp_extent e;
		memcpy(&e, t + h->extents.offset + (p.first_extent_index + j) * sizeof(e), sizeof(e));
		im->size += e.num_sectors * 512;
	}
	snprintf(im->list, sizeof(im->list), "%s%s.img", slot_dir(dir, sizeof(dir)), name);
	snprintf(im->piece, sizeof(im->piece), "%s.0000", im->list);
	int pf = open(im->piece, O_RDONLY | O_CLOEXEC);
	if (pf < 0) {
		pdie("%s", im->piece);
	}
	extents(pf, im, 512);
	close(pf);
	uint64_t need = im->size / 512;
	uint32_t j = 0;
	for (size_t x = 0; x < im->next && need > 0; x++, j++) {
		struct lp_extent e;
		uint64_t k = im->ext[x].length / 512 < need ? im->ext[x].length / 512 : need;
		memcpy(&e, t + h->extents.offset + (p.first_extent_index + j) * sizeof(e), sizeof(e));
		if (j >= p.num_extents || e.num_sectors != k || e.target_data != im->ext[x].physical / 512) {
			die("%s: its blocks are no longer where lp_metadata says: remove it and put it again", name);
		}
		need -= k;
	}
	if (j != p.num_extents) {
		die("%s: its blocks are no longer where lp_metadata says: remove it and put it again", name);
	}
}

/* -e: the extents lp_metadata gives each image, against its file's as they are now; then boot it once more */
static int
enable_again(void)
{
	static uint8_t blob[LP_GEOMETRY_SIZE + LP_METADATA_MAX];
	struct lp_header h;
	const uint8_t *t = lp_read(blob, &h, "boot");

	for (uint32_t i = 0; i < h.partitions.num_entries; i++) {
		struct image im;
		char name[36];
		lp_image(t, &h, i, &im, name);
		free(im.ext);
	}
	write_file(META "one_shot_boot", "1", 1, 0644);
	write_file(META "install_status", "0", 1, 0644);
	restorecon();
	sync();
	fputs("dsuput: the next boot boots the GSI, once\n", stderr);
	return 0;
}

/* --- -p PATCH -------------------------------------------------------------------------------------------------- */

struct patch_head {
	char magic[8];                  /* "HKPATCH1" */
	uint64_t image_size;
	uint32_t count, chunk;          /* pieces; their size, CHUNK (the image's last one may be shorter) */
	uint8_t image_digest[32];       /* the whole new image's, said at the end */
} __attribute__((packed));
struct patch_entry {
	uint32_t index, length;         /* the piece's: at index * chunk in the image, length bytes */
	uint8_t old_digest[32], new_digest[32];
} __attribute__((packed));
/* (then the pieces' new bytes, one after another, in the entries' order) */

struct span {
	uint64_t at, length, physical;  /* the image's bytes from at, on the device from physical */
};

/* a piece of the image, through the map (the device's spans) or, map NULL, through the file */
static void
piece_io(int fd, const struct span *map, size_t nmap, uint64_t at, uint8_t *buf, size_t len, int write_,
    const char *what)
{
	if (map == NULL) {
		if (write_) {
			pwrite_full(fd, buf, len, at, what);
		} else {
			pread_full(fd, buf, len, at, what);
		}
		return;
	}
	while (len > 0) {
		size_t k = 0;
		while (k < nmap && !(map[k].at <= at && at < map[k].at + map[k].length)) {
			k++;
		}
		if (k == nmap) {
			die("%s: the image's byte %llu is in no extent of lp_metadata's", what, (unsigned long long)at);
		}
		const uint64_t off = at - map[k].at;
		const size_t n = len < map[k].length - off ? len : (size_t)(map[k].length - off);
		if (write_) {
			pwrite_full(fd, buf, n, map[k].physical + off, what);
		} else {
			pread_full(fd, buf, n, map[k].physical + off, what);
		}
		buf += n;
		at += n;
		len -= n;
	}
}

enum { HOLDS_OTHER, HOLDS_OLD, HOLDS_NEW };

static int
holds(const uint8_t *buf, size_t n, const struct patch_entry *e)
{
	uint8_t d[32];

	sha256(buf, n, d);
	return memcmp(d, e->old_digest, 32) == 0 ? HOLDS_OLD : memcmp(d, e->new_digest, 32) == 0 ? HOLDS_NEW : HOLDS_OTHER;
}

static int
apply_patch(const char *path)
{
	static uint8_t blob[LP_GEOMETRY_SIZE + LP_METADATA_MAX];
	struct lp_header h;
	const uint8_t *t = lp_read(blob, &h, "patch");

	/* the system image's extents, and the device they are on: what first-stage init maps */
	struct span *map = NULL;
	size_t nmap = 0;
	uint64_t size = 0;
	char dev[64] = "";
	for (uint32_t i = 0; i < h.partitions.num_entries; i++) {
		struct lp_partition p;
		memcpy(&p, t + h.partitions.offset + i * sizeof(p), sizeof(p));
		p.name[sizeof(p.name) - 1] = 0;
		if (strcmp(p.name, "system_gsi") != 0) {
			continue;
		}
		map = calloc(p.num_extents ? p.num_extents : 1, sizeof(*map));
		for (uint32_t j = 0; j < p.num_extents; j++) {
			struct lp_extent e;
			struct lp_block_device b;
			memcpy(&e, t + h.extents.offset + (p.first_extent_index + j) * sizeof(e), sizeof(e));
			if (e.target_type != 0 || e.target_source >= h.block_devices.num_entries) {
				die("system_gsi: an extent of lp_metadata's that is not on a block device");
			}
			memcpy(&b, t + h.block_devices.offset + e.target_source * sizeof(b), sizeof(b));
			b.partition_name[sizeof(b.partition_name) - 1] = 0;
			if (dev[0] != 0 && strcmp(dev, b.partition_name) != 0) {
				die("system_gsi: on %s and on %s", dev, b.partition_name);
			}
			snprintf(dev, sizeof(dev), "%s", b.partition_name);
			map[nmap++] = (struct span){ size, e.num_sectors * 512, e.target_data * 512 };
			size += e.num_sectors * 512;
		}
	}
	if (nmap == 0) {
		die("%s: no system_gsi in it", SLOT "lp_metadata");
	}
	char devpath[128];
	snprintf(devpath, sizeof(devpath), "/dev/block/by-name/%s", dev);

	/* the patch */
	struct patch_head ph;
	int pf = open(path, O_RDONLY | O_CLOEXEC);
	if (pf < 0) {
		pdie("%s", path);
	}
	pread_full(pf, (uint8_t *)&ph, sizeof(ph), 0, path);
	if (memcmp(ph.magic, "HKPATCH1", 8) != 0 || ph.chunk != CHUNK || ph.count == 0 || ph.count > (1u << 20)) {
		die("%s: not a patch of mkpatch.py's", path);
	}
	if (ph.image_size != size) {
		die("%s: for an image of %llu bytes; the one installed has %llu", path, (unsigned long long)ph.image_size,
		    (unsigned long long)size);
	}
	struct patch_entry *pe = calloc(ph.count, sizeof(*pe));
	uint64_t *from = calloc(ph.count, sizeof(*from));
	pread_full(pf, (uint8_t *)pe, ph.count * sizeof(*pe), sizeof(ph), path);
	uint64_t data = sizeof(ph) + (uint64_t)ph.count * sizeof(*pe);
	for (uint32_t i = 0; i < ph.count; i++) {
		const uint64_t at = (uint64_t)pe[i].index * CHUNK;
		if (pe[i].length == 0 || pe[i].length > CHUNK || pe[i].length % 4096 != 0 || at + pe[i].length > size ||
		    (pe[i].length < CHUNK && at + pe[i].length != size)) {
			die("%s: its piece %u does not fit the image", path, pe[i].index);
		}
		from[i] = data;
		data += pe[i].length;
	}

	/* where the pieces are read and written: the device (O_DIRECT: what is on it, not a cache), and the file */
	uint8_t *buf = aligned_alloc(4096, CHUNK), *nbuf = aligned_alloc(4096, CHUNK);
	int raw = open(devpath, O_RDWR | O_DIRECT | O_CLOEXEC);
	if (buf == NULL || nbuf == NULL || raw < 0) {
		pdie("%s", devpath);
	}
	char dir[96], piece[160];
	snprintf(piece, sizeof(piece), "%ssystem_gsi.img.0000", slot_dir(dir, sizeof(dir)));
	int file = open(piece, O_RDWR | O_CLOEXEC);

	/* every piece checked before any is written: the patch's bytes, and what each place holds */
	unsigned raw_ok = 0, raw_new = 0, file_ok = 0, file_new = 0;
	int *state_raw = calloc(ph.count, sizeof(int)), *state_file = calloc(ph.count, sizeof(int));
	for (uint32_t i = 0; i < ph.count; i++) {
		const uint64_t at = (uint64_t)pe[i].index * CHUNK;
		uint8_t d[32];
		pread_full(pf, nbuf, pe[i].length, from[i], path);
		sha256(nbuf, pe[i].length, d);
		if (memcmp(d, pe[i].new_digest, 32) != 0) {
			die("%s: its piece %u is not what it says it is: a damaged download", path, pe[i].index);
		}
		piece_io(raw, map, nmap, at, buf, pe[i].length, 0, devpath);
		state_raw[i] = holds(buf, pe[i].length, &pe[i]);
		raw_ok += state_raw[i] != HOLDS_OTHER;
		raw_new += state_raw[i] == HOLDS_NEW;
		if (file >= 0) {
			piece_io(file, NULL, 0, at, buf, pe[i].length, 0, piece);
			state_file[i] = holds(buf, pe[i].length, &pe[i]);
			file_ok += state_file[i] != HOLDS_OTHER;
			file_new += state_file[i] == HOLDS_NEW;
		}
		progress("checking", "system_gsi", i + 1, ph.count);
	}
	int fd_w;
	const struct span *m;
	const char *what;
	int *state;
	unsigned done;
	if (raw_ok == ph.count) {
		fd_w = raw, m = map, what = devpath, state = state_raw, done = raw_new;
		fprintf(stderr, "dsuput: %s holds the image's %u pieces as they were, where lp_metadata says\n", devpath,
		    ph.count - raw_new);
	} else if (file >= 0 && file_ok == ph.count) {
		fd_w = file, m = NULL, what = piece, state = state_file, done = file_new;
		fprintf(stderr, "dsuput: %s holds the image's %u pieces as they were (%s does not: %u of %u)\n", piece,
		    ph.count - file_new, devpath, raw_ok, ph.count);
	} else {
		die("not the image this patch is for: of its %u pieces, %s holds %u, %s %u%s", ph.count, devpath, raw_ok,
		    piece, file_ok, file < 0 ? " (not there)" : "");
	}
	if (done == ph.count) {
		fputs("dsuput: the patch is in it already\n", stderr);
		return 0;
	}

	/* written, then read back */
	for (uint32_t i = 0; i < ph.count; i++) {
		if (state[i] == HOLDS_OLD) {
			pread_full(pf, nbuf, pe[i].length, from[i], path);
			piece_io(fd_w, m, nmap, (uint64_t)pe[i].index * CHUNK, nbuf, pe[i].length, 1, what);
		}
		progress("writing", "system_gsi", i + 1, ph.count);
	}
	if (fsync(fd_w) != 0) {
		pdie("%s", what);
	}
	if (m == NULL) {
		/* (read back from the file's blocks, not from its pages) */
		(void)posix_fadvise(fd_w, 0, 0, POSIX_FADV_DONTNEED);
	}
	for (uint32_t i = 0; i < ph.count; i++) {
		piece_io(fd_w, m, nmap, (uint64_t)pe[i].index * CHUNK, buf, pe[i].length, 0, what);
		if (holds(buf, pe[i].length, &pe[i]) != HOLDS_NEW) {
			die("%s: the piece %u read back is not what was written", what, pe[i].index);
		}
		progress("reading back", "system_gsi", i + 1, ph.count);
	}
	fprintf(stderr, "dsuput: system_gsi: %u pieces written; the image is now the one of sha256 ", ph.count - done);
	for (int i = 0; i < 32; i++) {
		fprintf(stderr, "%02x", ph.image_digest[i]);
	}
	fputs("\ndsuput: to boot it: gsi_tool enable -s (or dsuput -e), then reboot\n", stderr);
	return 0;
}

/* /data straight on userdata, f2fs or ext4 (on device-mapper gsid installs a GSI as it is): userdata as lp_metadata
 * gives it, and the blocks the images' extents are of */
static struct device
data_device(struct statfs *fs, uint32_t *block)
{
	struct stat d, u;
	if (stat("/data", &d) != 0) {
		pdie("/data");
	}
	if (stat(USERDATA, &u) != 0 || !S_ISBLK(u.st_mode)) {
		pdie("%s", USERDATA);
	}
	if (d.st_dev != u.st_rdev) {
		char dm[64];
		snprintf(dm, sizeof(dm), "/sys/dev/block/%u:%u/dm", major(d.st_dev), minor(d.st_dev));
		if (access(dm, F_OK) == 0) {
			die("/data is on device-mapper: DSU Sideloader (gsi_tool) installs a GSI there itself");
		}
		die("/data (%u:%u) is not on userdata (%u:%u)", major(d.st_dev), minor(d.st_dev), major(u.st_rdev),
		    minor(u.st_rdev));
	}
	if (statfs("/data", fs) != 0) {
		pdie("/data");
	}
	if (fs->f_type != F2FS_SUPER_MAGIC && fs->f_type != EXT4_SUPER_MAGIC) {
		die("/data is neither f2fs nor ext4 (%#lx)", (unsigned long)fs->f_type);
	}

	struct device dev = { 0 };
	unsigned int iomin = 0;
	int alignoff = 0, ssz = 0;
	int ufd = open(USERDATA, O_RDONLY | O_CLOEXEC);
	if (ufd < 0 || ioctl(ufd, BLKGETSIZE64, &dev.size) != 0 || ioctl(ufd, BLKIOMIN, &iomin) != 0 ||
	    ioctl(ufd, BLKALIGNOFF, &alignoff) != 0 || ioctl(ufd, BLKSSZGET, &ssz) != 0) {
		pdie("%s", USERDATA);
	}
	close(ufd);
	dev.alignment = iomin;
	dev.alignment_offset = alignoff < 0 ? 0 : (uint32_t)alignoff;
	dev.logical_block_size = (uint32_t)ssz;
	*block = dev.logical_block_size > fs->f_bsize ? dev.logical_block_size : (uint32_t)fs->f_bsize;
	if (*block % 512 != 0) {
		die("/data's blocks are of %u bytes", *block);
	}
	return dev;

}

/* what is left of /data's room besides the images: a twentieth of it, 2 GB at least */
static uint64_t
spare_room(const struct statfs *fs)
{
	uint64_t total = (uint64_t)fs->f_blocks * fs->f_bsize;

	return total / 20 > (2ULL << 30) ? total / 20 : 2ULL << 30;
}

/* --- -g USERDATA_MB ---------------------------------------------------------------------------------------------- */

static uint32_t
le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* f2fs's checksum: CRC-32 (little-endian, neither end inverted) from its magic number */
static uint32_t
f2fs_crc(const uint8_t *p, size_t n)
{
	uint32_t crc = F2FS_SUPER_MAGIC;

	while (n--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++) {
			crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
		}
	}
	return crc;
}

/* a checkpoint block (struct f2fs_checkpoint) whose checksum holds: its version */
static int
f2fs_cp_block(const uint8_t *b, uint64_t *ver)
{
	uint32_t off = le32(b + 164);   /* checksum_offset, from the end of its fixed part to the block's last word */

	if (off < 192 || off > 4092 || f2fs_crc(b, off) != le32(b + off)) {
		return 0;
	}
	*ver = le64(b);
	return 1;
}

enum { FS_NONE, FS_F2FS, FS_EXT4 };

/* the file system the GSI's init made in its userdata (none yet: zeros, as put), and its size in bytes; an f2fs must
 * have been unmounted cleanly -- its newest checkpoint an unmount's */
static int
userdata_fs(int fd, const char *what, uint64_t *bytes)
{
	uint8_t b[4096];
	const uint8_t *s = b + 1024;

	pread_full(fd, b, sizeof(b), 0, what);
	if (le32(s) == F2FS_SUPER_MAGIC) {
		uint32_t log_block = le32(s + 16), log_seg = le32(s + 20), cp_at = le32(s + 76), flags = 0;
		uint64_t count = le64(s + 36), newest = 0;
		int found = 0;

		if (log_block != 12 || log_seg < 1 || log_seg > 12) {
			die("%s: an f2fs of blocks of 2^%u bytes, 2^%u of them a segment", what, log_block, log_seg);
		}
		/* the two checkpoint packs, a segment apart: each whole when its first and last block are, of one version */
		for (int k = 0; k < 2; k++) {
			uint64_t at = ((uint64_t)cp_at + ((uint64_t)k << log_seg)) << 12, ver, last;
			pread_full(fd, b, sizeof(b), at, what);
			uint32_t blocks = le32(b + 136), f = le32(b + 132);
			if (!f2fs_cp_block(b, &ver) || blocks < 2 || blocks > (1u << log_seg)) {
				continue;
			}
			pread_full(fd, b, sizeof(b), at + ((uint64_t)(blocks - 1) << 12), what);
			if (!f2fs_cp_block(b, &last) || last != ver) {
				continue;
			}
			if (!found || (int64_t)(ver - newest) > 0) {
				newest = ver;
				flags = f;
				found = 1;
			}
		}
		if (!found) {
			die("%s: an f2fs neither of whose checkpoints is whole", what);
		}
		if (!(flags & 1)) {   /* CP_UMOUNT_FLAG */
			die("%s: its f2fs was not unmounted cleanly when the GSI last ran (its newest checkpoint is not an "
			    "unmount's): start the GSI and reboot from it (adb reboot), then dsuput -g again", what);
		}
		*bytes = count << 12;
		return FS_F2FS;
	}
	if ((le32(s + 56) & 0xffff) == EXT4_SUPER_MAGIC) {
		uint64_t count = le32(s + 4);   /* s_blocks_count_lo; _hi with 64bit (incompat 0x80) */
		if (le32(s + 96) & 0x80) {
			count |= (uint64_t)le32(s + 0x150) << 32;
		}
		*bytes = count << (10 + le32(s + 24));
		return FS_EXT4;
	}
	for (size_t i = 0; i < sizeof(b); i++) {
		if (b[i] != 0) {
			die("%s: neither f2fs nor ext4 in it", what);
		}
	}
	*bytes = 0;
	return FS_NONE;
}

/* one of the phone's tools, its output with dsuput's; "y" its answer if it asks one (resize.f2fs of f2fs-tools after
 * 1.16.0 asks whether to go on: -F skips the question there, which Android 12's does not know -- its -f forces --
 * and Android 10's has no flag of the kind) */
static int
run_tool(const char *const argv[])
{
	int p[2], status;

	fputs("dsuput:", stderr);
	for (int i = 0; argv[i] != NULL; i++) {
		fprintf(stderr, " %s", argv[i]);
	}
	fputc('\n', stderr);
	if (pipe2(p, O_CLOEXEC) != 0 || write(p[1], "y\n", 2) != 2) {
		pdie("a pipe");
	}
	close(p[1]);
	pid_t pid = fork();
	if (pid == 0) {
		dup2(p[0], 0);
		dup2(2, 1);
		execv(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(p[0]);
	if (pid < 0 || waitpid(pid, &status, 0) != pid) {
		pdie("%s", argv[0]);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* -g: the GSI's userdata made USERDATA_MB where it is, its file system with it */
static int
grow_userdata(uint64_t mb)
{
	static uint8_t blob[LP_GEOMETRY_SIZE + LP_METADATA_MAX];
	struct statfs fs;
	struct lp_header h;
	struct lp_geometry g;
	struct lp_block_device b;
	uint32_t block;
	uint64_t fs_had, fs_now;

	data_device(&fs, &block);
	const uint8_t *t = lp_read(blob, &h, "make bigger");
	if (h.partitions.num_entries < 1 || h.partitions.num_entries > 4 || h.block_devices.num_entries != 1) {
		die("%s: not as dsuput writes it", SLOT "lp_metadata");
	}
	memcpy(&g, blob, sizeof(g));
	memcpy(&b, t + h.block_devices.offset, sizeof(b));
	b.partition_name[sizeof(b.partition_name) - 1] = 0;
	if (g.magic != LP_GEOMETRY_MAGIC || strcmp(b.partition_name, "userdata") != 0) {
		die("%s: not as dsuput writes it", SLOT "lp_metadata");
	}
	struct device dev = { b.size, b.alignment, b.alignment_offset, g.logical_block_size };
	struct image img[4];
	char names[4][36];
	int nimg = (int)h.partitions.num_entries, ui = -1;
	for (int i = 0; i < nimg; i++) {
		lp_image(t, &h, (uint32_t)i, &img[i], names[i]);
		if (strcmp(names[i], "userdata_gsi") == 0) {
			ui = i;
		}
	}
	if (ui < 0) {
		die("%s: no userdata_gsi in it", SLOT "lp_metadata");
	}
	struct image *u = &img[ui];
	const uint64_t had = u->size, want = mb << 20;
	if (want < had) {
		die("userdata_gsi has %llu MB: it is made bigger, never smaller", (unsigned long long)(had >> 20));
	}
	if (want % block != 0) {
		die("blocks of %u bytes: %llu MB is not of whole ones", block, (unsigned long long)mb);
	}

	/* all that may refuse, before anything changes */
	int fd = open(u->piece, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		pdie("%s", u->piece);
	}
	const int kind = userdata_fs(fd, u->piece, &fs_had);
	if (want == had && (kind == FS_NONE || fs_had >= want)) {
		fprintf(stderr, "dsuput: userdata_gsi has %llu MB already\n", (unsigned long long)mb);
		return 0;
	}
	if (fs_had > had) {
		die("%s: its file system is bigger than lp_metadata maps", u->piece);
	}
	if (want > had) {
		uint64_t free_ = (uint64_t)fs.f_bavail * fs.f_bsize, spare = spare_room(&fs), more = want - had;
		struct stat st;
		/* (a -g that was stopped has allocated some of it, or all, already) */
		if (fstat(fd, &st) != 0) {
			pdie("%s", u->piece);
		}
		const uint64_t has = (uint64_t)st.st_blocks * 512;
		more -= has <= had ? 0 : has - had < more ? has - had : more;
		if (free_ < more + spare) {
			die("/data has %llu MB free: %llu MB more are needed, with %llu MB left over",
			    (unsigned long long)(free_ >> 20), (unsigned long long)(more >> 20),
			    (unsigned long long)(spare >> 20));
		}
	}
	if (fs.f_type == F2FS_SUPER_MAGIC) {
		int flags = 0;
		if (ioctl(fd, FS_IOC_GETFLAGS, &flags) != 0 || !(flags & FS_NOCOW_FL)) {
			die("%s: not pinned (f2fs would move its blocks from under the GSI)", u->piece);
		}
	}
	static const char *const tools[][2] = {
		[FS_F2FS] = { "/system/bin/fsck.f2fs", "/system/bin/resize.f2fs" },
		[FS_EXT4] = { "/system/bin/e2fsck", "/system/bin/resize2fs" },
	};
	for (int i = 0; kind != FS_NONE && i < 2; i++) {
		if (access(tools[kind][i], X_OK) != 0) {
			pdie("%s", tools[kind][i]);
		}
	}
	if (kind == FS_F2FS) {
		const char *const check[] = { tools[FS_F2FS][0], "-f", "--dry-run", u->piece, NULL };
		if (run_tool(check) != 0) {
			die("%s: fsck.f2fs finds its f2fs not whole; nothing is changed", u->piece);
		}
	} else if (kind == FS_EXT4) {
		const char *const check[] = { tools[FS_EXT4][0], "-f", "-y", u->piece, NULL };
		if (run_tool(check) >= 4) {
			die("%s: e2fsck leaves errors in its ext4; it is not made bigger", u->piece);
		}
	}

	if (want > had) {
		/* the rest allocated, pinned as the rest is (f2fs can allocate a part and say EAGAIN: again, as long as it
		 * gets further) */
		off_t got = -1;
		while (fallocate(fd, 0, (off_t)had, (off_t)(want - had)) != 0) {
			struct stat st;
			if (errno != EAGAIN || fstat(fd, &st) != 0 || st.st_size <= got) {
				pdie("%s: allocating %llu bytes", u->piece, (unsigned long long)want);
			}
			got = st.st_size;
		}
		if (fs.f_type == F2FS_SUPER_MAGIC) {
			uint32_t moved = 1;
			if (ioctl(fd, F2FS_IOC_GET_PIN_FILE, &moved) != 0 || moved != 0) {
				die("%s: f2fs does not keep it pinned", u->piece);
			}
		}
		/* zeros into what is added: none of /data's old bytes in the GSI's free blocks, and the same that the
		 * blocks are read for below */
		uint8_t *buf = aligned_alloc(4096, CHUNK);
		int raw = open(USERDATA, O_RDONLY | O_DIRECT | O_CLOEXEC);
		if (buf == NULL || raw < 0) {
			pdie("%s", USERDATA);
		}
		memset(buf, 0, CHUNK);
		for (uint64_t off = had; off < want;) {
			size_t n = want - off < CHUNK ? (size_t)(want - off) : CHUNK;
			pwrite_full(fd, buf, n, off, u->piece);
			off += n;
			progress("zeroing", u->name, off - had, want - had);
		}
		if (fsync(fd) != 0) {
			pdie("%s", u->piece);
		}
		/* its extents now: the blocks it had where they were */
		struct ext *old = u->ext;
		size_t nold = u->next;
		u->ext = NULL;
		u->size = want;
		extents(fd, u, block);
		for (size_t i = 0, j = 0; i < nold && old[i].logical < had; i++) {
			const struct ext *o = &old[i];
			const uint64_t end = o->logical + o->length < had ? o->logical + o->length : had;
			while (j < u->next && u->ext[j].logical + u->ext[j].length <= o->logical) {
				j++;
			}
			const struct ext *e = j < u->next ? &u->ext[j] : NULL;
			if (e == NULL || e->logical > o->logical || e->logical + e->length < end ||
			    e->physical + (o->logical - e->logical) != o->physical) {
				die("%s: its blocks moved while it was allocated further; lp_metadata still maps the old size",
				    u->piece);
			}
		}
		free(old);
		/* what first-stage init will map: userdata where the new extents are, zeros there */
		uint64_t checked = 0;
		for (size_t i = 0; i < u->next; i++) {
			const struct ext *e = &u->ext[i];
			const uint64_t from = e->logical > had ? e->logical : had;
			const uint64_t to = e->logical + e->length < want ? e->logical + e->length : want;
			for (uint64_t x = from; x < to;) {
				size_t n = to - x < CHUNK ? (size_t)(to - x) : CHUNK;
				pread_full(raw, buf, n, e->physical + (x - e->logical), USERDATA);
				for (size_t k = 0; k < n; k++) {
					if (buf[k] != 0) {
						die("%s: userdata does not hold, at its new extents, the zeros written; lp_metadata "
						    "still maps the old size", u->piece);
					}
				}
				x += n;
				checked += n;
				progress("checking", u->name, checked, want - had);
			}
		}
		close(raw);
		free(buf);
		lp_metadata(SLOT "lp_metadata", img, nimg, &dev, replace_file);
		restorecon();
		fprintf(stderr, "dsuput: userdata_gsi: %llu MB, lp_metadata with it\n", (unsigned long long)mb);
	}
	close(fd);

	/* its file system to the size */
	const char *what = kind == FS_F2FS ? "f2fs" : "ext4";
	if (kind == FS_NONE) {
		fputs("dsuput: no file system in it yet: the GSI's init makes one, of all of it, at its first start\n", stderr);
	} else {
		const char *const f2fs_grow[] = { tools[FS_F2FS][1], u->piece, NULL };
		const char *const f2fs_check[] = { tools[FS_F2FS][0], "-f", "--dry-run", u->piece, NULL };
		const char *const ext4_grow[] = { tools[FS_EXT4][1], u->piece, NULL };
		const char *const ext4_check[] = { tools[FS_EXT4][0], "-f", "-n", u->piece, NULL };
		/* (the resizer moves the file system's own blocks: adb's session gone, or a ^C, is no reason to stop it half
		 * way. What is ignored here is ignored by the program it starts) */
		signal(SIGHUP, SIG_IGN);
		signal(SIGINT, SIG_IGN);
		signal(SIGTERM, SIG_IGN);
		if (run_tool(kind == FS_F2FS ? f2fs_grow : ext4_grow) != 0) {
			die("%s: the %s not grown, and perhaps damaged where the resizer stopped: fsck it, or put back a copy",
			    u->piece, what);
		}
		if (run_tool(kind == FS_F2FS ? f2fs_check : ext4_check) != 0) {
			die("%s: the %s grown, but its check finds it not whole: put back a copy", u->piece, what);
		}
		fd = open(u->piece, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			pdie("%s", u->piece);
		}
		userdata_fs(fd, u->piece, &fs_now);
		close(fd);
		if (fs_now <= fs_had) {
			die("%s: the %s still has %llu MB", u->piece, what, (unsigned long long)(fs_now >> 20));
		}
		fprintf(stderr, "dsuput: its %s: %llu MB, was %llu\n", what, (unsigned long long)(fs_now >> 20),
		    (unsigned long long)(fs_had >> 20));
	}
	sync();
	fputs("dsuput: the GSI's next start makes iOS's data volume as big as the room (start.sh), and the kernel its "
	    "container\n", stderr);
	return 0;
}

/* where the slot's image files are: install_dir says (gsid's: /data/gsi/dsu/dsu/), else dsuput's */
static const char *
slot_dir(char *buf, size_t n)
{
	int fd = open(SLOT "install_dir", O_RDONLY | O_CLOEXEC);
	ssize_t k = fd < 0 ? -1 : read(fd, buf, n - 1);

	if (fd >= 0) {
		close(fd);
	}
	if (k <= 0 || buf[0] != '/') {
		snprintf(buf, n, "%s", DATA_DIR);
		return buf;
	}
	buf[k] = 0;
	while (k > 0 && (buf[k - 1] == '\n' || buf[k - 1] == 0)) {
		buf[--k] = 0;
	}
	if (k > 0 && buf[k - 1] != '/' && (size_t)k + 1 < n) {
		buf[k++] = '/';
		buf[k] = 0;
	}
	return buf;
}

static void __attribute__((noreturn))
usage(void)
{
	fputs("usage: dsuput [-u USERDATA_MB] IMAGE\n"
	      "       dsuput [-u USERDATA_MB] - SIZE    (the image on standard input)\n"
	      "       dsuput -e                         (boot it once more)\n"
	      "       dsuput -r                         (remove it)\n"
	      "       dsuput -p PATCH                   (make it the next image: mkpatch.py's pieces)\n"
	      "       dsuput -g USERDATA_MB             (make its userdata that big, its data kept)\n", stderr);
	exit(2);
}

int
main(int argc, char **argv)
{
	uint64_t userdata_mb = 4096, grow_mb = 0, size;
	int opt, remove = 0, again = 0, in;
	const char *patch = NULL;

	while ((opt = getopt(argc, argv, "erg:p:u:")) != -1) {
		switch (opt) {
		case 'g':
			grow_mb = number(optarg);
			if (grow_mb < USERDATA_LEAST || grow_mb > USERDATA_MOST) {
				die("-g: at least %u (MB)", USERDATA_LEAST);
			}
			break;
		case 'p':
			patch = optarg;
			break;
		case 'e':
			again = 1;
			break;
		case 'r':
			remove = 1;
			break;
		case 'u':
			userdata_mb = number(optarg);
			if (userdata_mb < USERDATA_LEAST || userdata_mb > USERDATA_MOST) {
				die("-u: at least %u (MB)", USERDATA_LEAST);
			}
			break;
		default:
			usage();
		}
	}
	if (geteuid() != 0) {
		die("root is needed");
	}
	/* (a write to adb's dead session fails rather than kills: the install is undone, not left half made) */
	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (access(META "booted", F_OK) == 0) {
		die("a DSU system is what runs now: reboot into the phone's own first");
	}
	if (remove || again || patch != NULL || grow_mb != 0) {
		if (optind != argc || remove + again + (patch != NULL) + (grow_mb != 0) != 1) {
			usage();
		}
		return patch != NULL ? apply_patch(patch) : remove ? remove_all() : again ? enable_again() :
		    grow_userdata(grow_mb);
	}
	if (argc - optind == 1 && strcmp(argv[optind], "-") != 0) {
		struct stat st;
		in = open(argv[optind], O_RDONLY | O_CLOEXEC);
		if (in < 0 || fstat(in, &st) != 0) {
			pdie("%s", argv[optind]);
		}
		size = (uint64_t)st.st_size;
	} else if (argc - optind == 2 && strcmp(argv[optind], "-") == 0) {
		in = 0;
		size = number(argv[optind + 1]);
	} else {
		usage();
	}
	if (size == 0 || size % 4096 != 0) {
		die("the image's size, %llu bytes, is not of whole 4 KiB blocks", (unsigned long long)size);
	}
	if (access(META "install_status", F_OK) == 0) {
		die("a DSU system is installed already: remove it first (dsuput -r, gsi_tool wipe or DSU Sideloader)");
	}

	struct statfs fs;
	uint32_t block;
	struct device dev = data_device(&fs, &block);
	if (size % block != 0) {
		die("blocks of %u bytes: the image's size is not of whole ones", block);
	}

	uint64_t want = size + (userdata_mb << 20);
	uint64_t free_ = (uint64_t)fs.f_bavail * fs.f_bsize, spare = spare_room(&fs);
	if (size > free_ || free_ < want + spare) {
		die("/data has %llu MB free: %llu MB are needed, with %llu MB left over", (unsigned long long)(free_ >> 20),
		    (unsigned long long)(want >> 20), (unsigned long long)(spare >> 20));
	}

	tracking = 1;
	mkdir("/data/gsi", 0700);
	if (mkdir(DATA_DIR, 0755) != 0 && errno != EEXIST) {
		pdie("%s", DATA_DIR);
	}
	if (mkdir(SLOT, 0755) != 0 && errno != EEXIST) {
		pdie("%s", SLOT);
	}
	uint8_t *buf = aligned_alloc(4096, CHUNK);
	int raw = open(USERDATA, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (buf == NULL || raw < 0) {
		pdie("%s", USERDATA);
	}

	struct image img[2] = {
		{ .name = "system_gsi", .size = size, .attributes = LP_ATTR_READONLY },
		{ .name = "userdata_gsi", .size = userdata_mb << 20 },
	};
	put_image(&img[0], in, (uint32_t)fs.f_type, raw, block, buf);
	fprintf(stderr, "dsuput: system_gsi: sha256 ");
	for (int i = 0; i < 32; i++) {
		fprintf(stderr, "%02x", img[0].digest[i]);
	}
	fputc('\n', stderr);
	put_image(&img[1], -1, (uint32_t)fs.f_type, raw, block, buf);

	size_t ne = lp_metadata(SLOT "lp_metadata", img, 2, &dev, write_file);
	write_file(SLOT "install_dir", DATA_DIR, strlen(DATA_DIR), 0644);
	write_file(SLOT "complete", "OK", 2, 0644);
	write_file(META "active", "dsu", 3, 0644);
	write_file(META "one_shot_boot", "1", 1, 0644);
	write_file(META "install_status", "0", 1, 0644);
	restorecon();
	sync();
	fprintf(stderr, "dsuput: the next boot boots the GSI, once (%llu MB and %llu MB of userdata in %zu extents)\n",
	    (unsigned long long)(size >> 20), (unsigned long long)userdata_mb, ne);
	return 0;
}

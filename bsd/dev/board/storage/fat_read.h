/*
 * Files of a FAT volume, read by their paths: the partition a Snapdragon phone keeps its modem's firmware on (FAT16, on some FAT32) has
 * folders of files the modem asks for one at a time (bsd/dev/board/modem/modem_files.c). Reading alone; there is no writing in it.
 *
 * It stands apart from any driver: where the bytes come from is a function of the caller's, so tests/fat_read_test.c runs it on the host.
 * Nothing on the volume is believed: every number is held to the volume's size, and a chain of clusters to as many as there are.
 */
#ifndef DARWIN_FAT_READ_H
#define DARWIN_FAT_READ_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

#define FAT_WINDOW              4096u           /* bytes of the volume kept, for its table and its folders */
#define FAT_NAME_MAX            255u
#define FAT_NAME_PIECES         20u             /* entries a long name takes at most, of 13 characters each */

struct fat_volume {
	/* the caller's: LENGTH bytes at OFFSET, 0 or an error; the volume's size; FAT_WINDOW bytes of memory */
	int (*read)(void *context, uint64_t offset, uint8_t *to, uint64_t length);
	void *context;
	uint64_t size;
	uint8_t *window;
	/* fat_open()'s */
	uint64_t window_at;                     /* ~0: the window has nothing */
	uint64_t table, folder, data;           /* where the table, FAT16's first folder and cluster 2 begin */
	uint32_t folder_bytes, cluster_bytes, clusters, first;  /* first: FAT32's first folder's cluster */
	bool wide;                              /* FAT32 */
};

struct fat_file {
	uint32_t cluster, size;                 /* cluster 0: an empty file, or FAT16's first folder */
	bool folder;
};

static inline uint32_t
fat_le(const uint8_t *p, unsigned bytes)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < bytes; i++) {
		v |= (uint32_t)p[i] << (8 * i);
	}
	return v;
}

/* LENGTH bytes (32 at most, not across a window's edge) at OFFSET, in the window; NULL: not to be read. */
static inline const uint8_t *
fat_look(struct fat_volume *v, uint64_t offset, uint32_t length)
{
	const uint64_t at = offset & ~(uint64_t)(FAT_WINDOW - 1);

	if (offset > v->size || length > v->size - offset || offset - at + length > FAT_WINDOW) {
		return NULL;
	}
	if (v->window_at != at) {
		const uint64_t take = v->size - at < FAT_WINDOW ? v->size - at : FAT_WINDOW;

		v->window_at = ~0ull;
		if (v->read(v->context, at, v->window, take) != 0) {
			return NULL;
		}
		v->window_at = at;
	}
	return v->window + (offset - at);
}

/* Whether it is a FAT16 or FAT32 volume, and where its parts are. */
static inline bool
fat_open(struct fat_volume *v)
{
	uint8_t b[64];
	uint32_t sector, sectors, reserved, tables, entries, table_sectors, start;
	uint64_t total;

	v->window_at = ~0ull;
	if (v->size < 512 || v->read(v->context, 0, v->window, 512) != 0 || v->window[510] != 0x55 || v->window[511] != 0xaa) {
		return false;
	}
	memcpy(b, v->window, sizeof(b));
	sector = fat_le(b + 11, 2);
	sectors = b[13];
	reserved = fat_le(b + 14, 2);
	tables = b[16];
	entries = fat_le(b + 17, 2);
	total = fat_le(b + 19, 2) != 0 ? fat_le(b + 19, 2) : fat_le(b + 32, 4);
	table_sectors = fat_le(b + 22, 2) != 0 ? fat_le(b + 22, 2) : fat_le(b + 36, 4);
	if (sector < 512 || sector > 4096 || (sector & (sector - 1)) != 0 || sectors == 0 || (sectors & (sectors - 1)) != 0 ||
	    reserved == 0 || tables == 0 || tables > 4 || table_sectors == 0 || table_sectors > (1u << 28) / sector) {
		return false;
	}
	start = (entries * 32 + sector - 1) / sector;
	v->table = (uint64_t)reserved * sector;
	v->folder = v->table + (uint64_t)tables * table_sectors * sector;
	v->folder_bytes = entries * 32;
	v->data = v->folder + (uint64_t)start * sector;
	v->cluster_bytes = sector * sectors;
	if (total * sector > v->size || v->data >= total * sector) {
		return false;
	}
	v->clusters = (uint32_t)((total * sector - v->data) / v->cluster_bytes);
	/* (which kind it is goes by the number of clusters and by nothing else: Microsoft's own rule) */
	if (v->clusters < 4085) {
		return false;                           /* FAT12: no phone's */
	}
	v->wide = v->clusters >= 65525;
	v->first = v->wide ? fat_le(b + 44, 4) : 0;
	return v->wide == (entries == 0) && (uint64_t)(v->clusters + 2) * (v->wide ? 4 : 2) <= (uint64_t)table_sectors * sector;
}

/* The cluster after CLUSTER; 0: it is the last, or what follows is not one. *BAD where the chain is broken. */
static inline uint32_t
fat_next(struct fat_volume *v, uint32_t cluster, bool *bad)
{
	const uint32_t width = v->wide ? 4 : 2;
	const uint8_t *p = fat_look(v, v->table + (uint64_t)cluster * width, width);
	uint32_t next;

	if (p == NULL) {
		*bad = true;
		return 0;
	}
	next = fat_le(p, width) & (v->wide ? 0x0fffffffu : 0xffffu);
	if (next >= (v->wide ? 0x0ffffff8u : 0xfff8u)) {
		return 0;
	}
	if (next < 2 || next >= v->clusters + 2) {
		*bad = true;
		return 0;
	}
	return next;
}

static inline char
fat_lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static inline bool
fat_same(const char *a, const char *b, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		if (a[i] == 0 || fat_lower(a[i]) != fat_lower(b[i])) {
			return false;
		}
	}
	return a[length] == 0;
}

/* a long name as its entries come, the last piece first */
struct fat_long {
	char name[FAT_NAME_PIECES * 13 + 1];
	uint8_t next, sum;                      /* the piece that is to come (0: all are here), and the short name's sum */
	bool good;
};

static inline void
fat_long_piece(struct fat_long *l, const uint8_t *e)
{
	static const uint8_t places[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	const unsigned piece = e[0] & 0x3f;

	if ((e[0] & 0x40) != 0) {
		*l = (struct fat_long){ .next = (uint8_t)piece, .sum = e[13], .good = piece >= 1 && piece <= FAT_NAME_PIECES };
	}
	if (!l->good || piece == 0 || piece != l->next || e[13] != l->sum) {
		l->good = false;
		return;
	}
	for (unsigned i = 0; i < 13; i++) {
		const uint32_t c = fat_le(e + places[i], 2);

		/* (a character that is not ASCII is none of a name asked for here) */
		l->name[(piece - 1) * 13 + i] = c == 0 || c == 0xffff ? 0 : c < 0x80 ? (char)c : '\x01';
	}
	l->next--;
}

/* Whether the entry E, after the long name L, has the name NAME of LENGTH characters. */
static inline bool
fat_named(const struct fat_long *l, const uint8_t *e, const char *name, size_t length)
{
	char brief[13];
	unsigned n = 0;
	uint8_t sum = 0;

	for (unsigned i = 0; i < 11; i++) {
		sum = (uint8_t)((sum >> 1 | sum << 7) + e[i]);
	}
	if (l->good && l->next == 0 && l->sum == sum && fat_same(l->name, name, length)) {
		return true;
	}
	for (unsigned i = 0; i < 8 && e[i] != ' '; i++) {
		brief[n++] = (char)e[i];
	}
	if (e[8] != ' ') {
		brief[n++] = '.';
		for (unsigned i = 8; i < 11 && e[i] != ' '; i++) {
			brief[n++] = (char)e[i];
		}
	}
	brief[n] = 0;
	return fat_same(brief, name, length);
}

/* The entry NAME of the folder IN: 0, ENOENT, or EIO where the folder cannot be read to its end. */
static inline int
fat_entry(struct fat_volume *v, const struct fat_file *in, const char *name, size_t length, struct fat_file *found)
{
	struct fat_long l = { .good = false };
	uint32_t cluster = in->cluster, walked = 0;
	bool bad = false;

	do {
		const uint64_t at = cluster == 0 ? v->folder : v->data + (uint64_t)(cluster - 2) * v->cluster_bytes;
		const uint32_t bytes = cluster == 0 ? v->folder_bytes : v->cluster_bytes;

		for (uint32_t i = 0; i < bytes; i += 32) {
			const uint8_t *e = fat_look(v, at + i, 32);

			if (e == NULL) {
				return EIO;
			}
			if (e[0] == 0) {
				return ENOENT;                  /* the folder's end */
			}
			if (e[0] == 0xe5) {
				l.good = false;                 /* one that was deleted */
			} else if ((e[11] & 0x3f) == 0x0f) {
				fat_long_piece(&l, e);
			} else {
				if ((e[11] & 0x08) == 0 && fat_named(&l, e, name, length)) {
					*found = (struct fat_file){ .size = fat_le(e + 28, 4), .folder = (e[11] & 0x10) != 0,
						.cluster = fat_le(e + 26, 2) | (v->wide ? (fat_le(e + 20, 2) & 0x0fffu) << 16 : 0) };
					return found->cluster == 1 || found->cluster >= v->clusters + 2 ||
					       (found->cluster == 0 && (found->folder || found->size != 0)) ? EIO : 0;
				}
				l.good = false;
			}
		}
		cluster = cluster == 0 ? 0 : fat_next(v, cluster, &bad);
	} while (cluster != 0 && ++walked < v->clusters);
	return bad || cluster != 0 ? EIO : ENOENT;
}

/* The file at PATH ("image/modem_pr/so/a.mbn", in any case): 0, ENOENT, or EIO. */
static inline int
fat_find(struct fat_volume *v, const char *path, struct fat_file *found)
{
	struct fat_file at = { .cluster = v->first, .folder = true };

	if (v->wide && (at.cluster < 2 || at.cluster >= v->clusters + 2)) {
		return EIO;
	}
	while (*path != 0) {
		size_t n = 0;
		int error;

		while (path[n] != 0 && path[n] != '/') {
			n++;
		}
		if (n != 0) {
			if (!at.folder || n > FAT_NAME_MAX) {
				return ENOENT;
			}
			if ((error = fat_entry(v, &at, path, n, &at)) != 0) {
				return error;
			}
		}
		path += n + (path[n] == '/');
	}
	if (at.folder) {
		return ENOENT;
	}
	*found = at;
	return 0;
}

/* The whole of FILE into TO, which has room for its size; clusters that lie one after the other are read at once. */
static inline int
fat_load(struct fat_volume *v, const struct fat_file *file, uint8_t *to)
{
	uint32_t cluster = file->cluster, left = file->size;
	bool bad = false;

	while (left != 0) {
		const uint32_t first = cluster;
		uint64_t run = v->cluster_bytes;
		int error;

		if (cluster == 0) {
			return EIO;                             /* it ends before its size does */
		}
		/* (what is left shrinks with every turn, so a chain that is a ring ends too) */
		while (run < left && (cluster = fat_next(v, cluster, &bad)) == first + run / v->cluster_bytes) {
			run += v->cluster_bytes;
		}
		if (bad) {
			return EIO;
		}
		run = run < left ? run : left;
		if (first - 2 + (run + v->cluster_bytes - 1) / v->cluster_bytes > v->clusters) {
			return EIO;
		}
		error = v->read(v->context, v->data + (uint64_t)(first - 2) * v->cluster_bytes, to, run);
		if (error != 0) {
			return error;
		}
		to += run;
		left -= (uint32_t)run;
	}
	return 0;
}

#endif /* DARWIN_FAT_READ_H */

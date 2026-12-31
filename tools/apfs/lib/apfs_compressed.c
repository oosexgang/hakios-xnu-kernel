/*
 * Compressed files (decmpfs, as Apple's file systems keep them): the header in the com.apple.decmpfs attribute, the contents in it
 * or in
 * the resource fork, each piece in zlib, LZVN, LZFSE or LZBITMAP; the pieces of a large file decompressed by several threads at once.
 */
#include "apfs_read.h"

#ifdef KERNEL
#include <libkern/zlib.h>
#else
#include <zlib.h>
#endif
#include "apfs_deflate.h"
#include "libdeflate/libdeflate.h"
#include "libzbitmap/libzbitmap.h"

/* ------------------------------------------------------------------ compressed files */

/* Just the decmpfs header: what a caller needs to report a size, and nothing more. */
int
apfs_cfile_header(struct apfs_vol *vol, const struct apfs_inode *ino, bool *compressed, uint32_t *type, uint64_t *size, bool *in_rsrc)
{
	uint8_t hdr[16];
	size_t n = 0;
	int error;

	*compressed = false;
	*type = 0;
	*size = 0;
	*in_rsrc = false;
	error = apfs_xattr_read(vol, ino->obj_id, APFS_DECMPFS_XATTR_NAME, hdr, sizeof(hdr), &n);
	if (error == ENOENT) {
		return 0;               /* not compressed */
	}
	if (error) {
		return error;
	}
	if (n < sizeof(hdr) || le32(hdr) != APFS_DECMPFS_MAGIC) {
		return 0;
	}
	*compressed = true;
	*type = le32(hdr + 4);
	*size = le64(hdr + 8);
	switch (*type) {
	case APFS_DECMPFS_TYPE_ZLIB_ATTR:
	case APFS_DECMPFS_TYPE_RAW_ATTR:
	case APFS_DECMPFS_TYPE_LZBITMAP_ATTR:
		*in_rsrc = false;
		return 0;
	case APFS_DECMPFS_TYPE_ZLIB_RSRC:
	case APFS_DECMPFS_TYPE_RAW_RSRC:
	case APFS_DECMPFS_TYPE_LZBITMAP_RSRC:
		*in_rsrc = true;
		return 0;
	default:
		apfs_log("inode %llu: decmpfs type %u is not supported\n", (unsigned long long)ino->obj_id, *type);
		return ENOTSUP;
	}
}

void
apfs_cfile_fini(struct apfs_cfile *cf)
{
	if (cf == NULL) {
		return;
	}
	if (cf->piece_off != NULL) {
		apfs_free(cf->piece_off, (size_t)cf->piece_count * sizeof(uint32_t));
	}
	if (cf->piece_len != NULL) {
		apfs_free(cf->piece_len, (size_t)cf->piece_count * sizeof(uint32_t));
	}
	if (cf->held_data != NULL) {
		apfs_free(cf->held_data, cf->held_cap);
	}
	if (cf->ra_data != NULL) {
		apfs_free(cf->ra_data, (size_t)APFS_RA_PIECES * APFS_DECMPFS_BLOCK_SIZE);
	}
	memset(cf, 0, sizeof(*cf));
	cf->held = APFS_NO_PIECE;
}

/*
 * Read the resource fork's table of pieces, once.  The fork is an HFS-Plus resource fork:
 * sixteen big-endian bytes giving the offset and length of the resource data and of the
 * resource map.  At that data offset sits a four-byte big-endian length, and the table
 * starts right after it -- a little-endian count, then an (offset, length) pair per piece,
 * the offsets measured from the start of the table.  The table is not at a fixed place:
 * the data offset is 256 in every file here, so the table lands at 260, but it has to be
 * read rather than assumed.
 */
/*
 * The table of an LZBITMAP resource fork (type 14): no resource-fork header, but straight
 * from its start n+1 little-endian offsets, piece i lying between the i-th and the next.
 */
static int
cfile_read_offsets(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf)
{
	uint32_t count = (uint32_t)((cf->size + APFS_DECMPFS_BLOCK_SIZE - 1) / APFS_DECMPFS_BLOCK_SIZE);
	size_t tbl_len = ((size_t)count + 1) * 4, got = 0;
	uint8_t *tbl;
	uint32_t i;
	int error;

	if (count == 0 || tbl_len > cf->rsrc_size) {
		apfs_log("inode %llu: an LZBITMAP resource fork of %llu bytes for %llu bytes of file\n",
		    (unsigned long long)ino->obj_id, (unsigned long long)cf->rsrc_size, (unsigned long long)cf->size);
		return EIO;
	}
	tbl = apfs_alloc(tbl_len);
	cf->piece_off = apfs_alloc((size_t)count * sizeof(uint32_t));
	cf->piece_len = apfs_alloc((size_t)count * sizeof(uint32_t));
	if (tbl == NULL || cf->piece_off == NULL || cf->piece_len == NULL) {
		error = ENOMEM;
		goto out;
	}
	cf->piece_count = count;
	cf->table_base = 0;
	error = apfs_read_stream(vol, cf->rsrc_id, cf->rsrc_size, 0, tbl, tbl_len, &got);
	if (error == 0 && got < tbl_len) {
		error = EIO;
	}
	for (i = 0; error == 0 && i < count; i++) {
		uint32_t a = le32(tbl + 4 * i), b = le32(tbl + 4 * (i + 1));

		if (b <= a || b > cf->rsrc_size) {
			apfs_log("inode %llu: LZBITMAP piece %u from %u to %u of a %llu-byte resource fork\n",
			    (unsigned long long)ino->obj_id, i, a, b, (unsigned long long)cf->rsrc_size);
			error = EIO;
			break;
		}
		cf->piece_off[i] = a;
		cf->piece_len[i] = b - a;
	}
out:
	if (tbl != NULL) {
		apfs_free(tbl, tbl_len);
	}
	return error;
}

static int
cfile_read_table(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf)
{
	struct apfs_xattr xa;
	uint8_t head[16];
	uint8_t *tbl = NULL;
	size_t got = 0, tbl_len;
	uint32_t i;
	int error;

	error = apfs_xattr_lookup(vol, ino->obj_id, APFS_RSRC_FORK_XATTR_NAME, &xa);
	if (error) {
		return error;
	}
	if ((xa.flags & APFS_XATTR_DATA_STREAM) == 0) {
		return ENOTSUP;         /* a resource fork small enough to be embedded */
	}
	cf->rsrc_id = xa.stream_id;
	cf->rsrc_size = xa.stream_size;
	if (cf->type == APFS_DECMPFS_TYPE_LZBITMAP_RSRC) {
		return cfile_read_offsets(vol, ino, cf);
	}

	error = apfs_read_stream(vol, cf->rsrc_id, cf->rsrc_size, 0, head, sizeof(head), &got);
	if (error) {
		return error;
	}
	if (got < sizeof(head)) {
		return EIO;
	}
	cf->table_base = (uint64_t)be32(head) + 4;
	if (cf->table_base + 4 > cf->rsrc_size) {
		return EIO;
	}
	error = apfs_read_stream(vol, cf->rsrc_id, cf->rsrc_size, cf->table_base, head, 4, &got);
	if (error) {
		return error;
	}
	if (got < 4) {
		return EIO;
	}
	cf->piece_count = le32(head);
	if (cf->piece_count == 0 || cf->piece_count != (uint32_t)((cf->size + APFS_DECMPFS_BLOCK_SIZE - 1) /
	    APFS_DECMPFS_BLOCK_SIZE)) {
		apfs_log("inode %llu: resource fork says %u pieces, %llu bytes needs %llu\n",
		    (unsigned long long)ino->obj_id, cf->piece_count,
		    (unsigned long long)cf->size, (unsigned long long)((cf->size + APFS_DECMPFS_BLOCK_SIZE - 1) /
		    APFS_DECMPFS_BLOCK_SIZE));
		return EIO;
	}
	tbl_len = (size_t)cf->piece_count * 8;
	if (cf->table_base + 4 + tbl_len > cf->rsrc_size) {
		return EIO;
	}
	cf->piece_off = apfs_alloc((size_t)cf->piece_count * sizeof(uint32_t));
	cf->piece_len = apfs_alloc((size_t)cf->piece_count * sizeof(uint32_t));
	tbl = apfs_alloc(tbl_len);
	if (cf->piece_off == NULL || cf->piece_len == NULL || tbl == NULL) {
		error = ENOMEM;
		goto out;
	}
	error = apfs_read_stream(vol, cf->rsrc_id, cf->rsrc_size, cf->table_base + 4, tbl, tbl_len, &got);
	if (error) {
		goto out;
	}
	if (got < tbl_len) {
		error = EIO;
		goto out;
	}
	for (i = 0; i < cf->piece_count; i++) {
		uint64_t off = le32(tbl + 8 * i);
		uint64_t len = le32(tbl + 8 * i + 4);

		if (len == 0 || cf->table_base + off + len > cf->rsrc_size) {
			error = EIO;
			goto out;
		}
		cf->piece_off[i] = (uint32_t)off;
		cf->piece_len[i] = (uint32_t)len;
	}
out:
	if (tbl != NULL) {
		apfs_free(tbl, tbl_len);
	}
	return error;
}

static int cfile_setup(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf);

/*
 * Worked out into a copy of its own and only then put in place: working it out reads the
 * tree, and a read can let go of the lock (nx_block_unlocked), so another reader of the same
 * file may be doing the same meanwhile -- whoever finishes second throws its copy away.
 */
int
apfs_cfile_init(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf)
{
	struct apfs_cfile mine;
	int error;

	if (cf->ready && cf->obj_id == ino->obj_id) {
		return 0;               /* already worked out, with its table and piece */
	}
	memset(&mine, 0, sizeof(mine));
	mine.held = APFS_NO_PIECE;
	error = cfile_setup(vol, ino, &mine);
	if (error) {
		return error;           /* (cfile_setup gave back what it had) */
	}
	if (cf->ready && cf->obj_id == ino->obj_id) {
		apfs_cfile_fini(&mine);
		return 0;
	}
	apfs_cfile_fini(cf);
	*cf = mine;
	return 0;
}

static int
cfile_setup(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf)
{
	int error;

	cf->obj_id = ino->obj_id;
	cf->held = APFS_NO_PIECE;

	error = apfs_cfile_header(vol, ino, &cf->compressed, &cf->type, &cf->size, &cf->in_rsrc);
	if (error) {
		return error;
	}
	if (!cf->compressed) {
		cf->ready = true;
		return 0;
	}
	if (cf->in_rsrc) {
		error = cfile_read_table(vol, ino, cf);
		if (error) {
			apfs_cfile_fini(cf);
			return error;
		}
		cf->held_cap = APFS_DECMPFS_BLOCK_SIZE;
	} else if (cf->size <= APFS_DECMPFS_BLOCK_SIZE) {
		/* the whole thing is in the attribute and fits: hold it as one piece */
		cf->held_cap = (size_t)cf->size;
		cf->piece_count = 1;
	} else {
		cf->held_cap = 0;       /* too big to hold; it is read afresh each time */
	}
	if (cf->held_cap != 0) {
		cf->held_data = apfs_alloc(cf->held_cap);
		if (cf->held_data == NULL) {
			apfs_cfile_fini(cf);
			return ENOMEM;
		}
	}
	cf->ready = true;
	return 0;
}

/*
 * libdeflate allocates its decompressor through these (apfs_deflate.c).  It frees by pointer
 * alone, so each block carries its own length in front of it, as for zlib below.
 */
void *
apfs_deflate_malloc(size_t size)
{
	size_t n = size + sizeof(size_t);
	uint8_t *p;

	if (size > (~(size_t)0) - sizeof(size_t)) {
		return NULL;
	}
	p = apfs_alloc(n);
	if (p == NULL) {
		return NULL;
	}
	memcpy(p, &n, sizeof(n));
	return p + sizeof(size_t);
}

void
apfs_deflate_free(void *ptr)
{
	uint8_t *p;
	size_t n;

	if (ptr == NULL) {
		return;
	}
	p = (uint8_t *)ptr - sizeof(size_t);
	memcpy(&n, p, sizeof(n));
	apfs_free(p, n);
}

/*
 * zlib asks for its own working memory through these.  The kernel's copy of zlib has no
 * allocator of its own -- a zeroed z_stream leaves zalloc NULL and inflateInit_ then calls
 * through it -- so they have to be set, and they are set on both sides so that the kernel
 * and the program on the build machine run the same code.  zfree is told only an address,
 * so each block carries its own length in front of it.
 */
static voidpf
apfs_zalloc(voidpf opaque, unsigned items, unsigned size)
{
	size_t n;
	uint8_t *p;

	(void)opaque;
	if (items == 0 || size == 0) {
		return Z_NULL;
	}
	if ((size_t)items > (~(size_t)0 - sizeof(size_t)) / size) {
		return Z_NULL;
	}
	n = (size_t)items * size + sizeof(size_t);
	p = apfs_alloc(n);
	if (p == NULL) {
		return Z_NULL;
	}
	memcpy(p, &n, sizeof(n));
	return p + sizeof(size_t);
}

static void
apfs_zfree(voidpf opaque, voidpf address)
{
	uint8_t *p;
	size_t n;

	(void)opaque;
	if (address == NULL) {
		return;
	}
	p = (uint8_t *)address - sizeof(size_t);
	memcpy(&n, p, sizeof(n));
	apfs_free(p, n);
}

/*
 * One zlib stream through libdeflate; a leading 0xff means the piece was stored, not
 * compressed.  libdeflate takes the whole stream at once and decodes with large tables:
 * over all 19149 pieces of the restore ramdisk, 740 MB/s on the build machine against
 * zlib's 344, and on the phone 1248 ms against 3834 for one reader (856 once its Adler-32
 * is the NEON one).  It checks the stream's Adler-32 just as zlib does.  A stream it will
 * not take is handed to zlib instead and counted, so that such a thing cannot go by
 * unnoticed -- none of the pieces in either Darwin volume is one.  `d` is the caller's
 * decompressor, NULL for one made here for this call alone.
 */
static int apfs_inflate_counted(struct apfs_nx *nx, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, size_t *out);

static int
apfs_inflate_fast(struct libdeflate_decompressor *d, const uint8_t *src, size_t src_len,
    uint8_t *dst, size_t dst_len, size_t *out, bool *fell_back)
{
	struct libdeflate_decompressor *own = NULL;
	enum libdeflate_result r;
	size_t got = 0;

	if (src_len == 0) {
		return EIO;
	}
	if (src[0] == 0xFF) {           /* stored, not compressed */
		size_t n = src_len - 1 < dst_len ? src_len - 1 : dst_len;

		memcpy(dst, src + 1, n);
		*out = n;
		return 0;
	}
	if (d == NULL) {
		own = libdeflate_alloc_decompressor();
		if (own == NULL) {
			return ENOMEM;
		}
		d = own;
	}
	r = libdeflate_zlib_decompress(d, src, src_len, dst, dst_len, &got);
	if (own != NULL) {
		libdeflate_free_decompressor(own);
	}
	if (r == LIBDEFLATE_SUCCESS) {
		*out = got;
		return 0;
	}
	*fell_back = true;              /* counted by the caller, which may not hold the lock now */
	return apfs_inflate_counted(NULL, src, src_len, dst, dst_len, out);
}

static int
apfs_inflate_counted(struct apfs_nx *nx, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, size_t *out)
{
	z_stream zs;
	int zerr;
	uint64_t t0;

	if (src_len == 0) {
		return EIO;
	}
	if (src[0] == 0xFF) {
		size_t n = src_len - 1;

		if (n > dst_len) {
			n = dst_len;
		}
		memcpy(dst, src + 1, n);
		*out = n;
		return 0;
	}
	t0 = apfs_ticks();
	memset(&zs, 0, sizeof(zs));
	zs.zalloc = apfs_zalloc;
	zs.zfree = apfs_zfree;
	zs.opaque = Z_NULL;
	zs.next_in = (Bytef *)(uintptr_t)src;
	zs.avail_in = (uInt)src_len;
	zs.next_out = (Bytef *)dst;
	zs.avail_out = (uInt)dst_len;
	if (inflateInit(&zs) != Z_OK) {
		return ENOMEM;
	}
	zerr = inflate(&zs, Z_FINISH);
	*out = (size_t)zs.total_out;
	inflateEnd(&zs);
	if (nx != NULL) {
		nx->inflate_ticks += apfs_ticks() - t0;
		nx->inflate_calls++;
		nx->inflate_in += src_len;
		nx->inflate_out += *out;
	}
	if (zerr != Z_STREAM_END && zerr != Z_OK && zerr != Z_BUF_ERROR) {
		return EIO;
	}
	return 0;
}

/*
 * The contents of a file whose bytes are in the com.apple.decmpfs attribute, from the
 * bytes after the header.
 *
 * Type 9 means they were stored as they are, with one marker byte in front.  All 23947
 * type-9 files in the Darwin 16.5 root file system have 0xcc there and exactly `want` bytes
 * after it, which is how the marker's length was settled; a payload that is already
 * exactly the right length is taken whole.
 */
/*
 * One piece of a compressed file by the file's method: zlib (types 3 and 4) as above;
 * LZBITMAP (13 and 14) -- what the Darwin 16 cryptexes use -- by libzbitmap (apfs_zbitmap.c):
 * a piece that starts with 'Z' is a stream of it, one whose first byte has its low four bits
 * set is stored after that byte.
 */
static int
apfs_decode_piece(uint32_t type, struct libdeflate_decompressor *d, const uint8_t *src,
    size_t src_len, uint8_t *dst, size_t dst_len, size_t *out, bool *fell_back)
{
	if (type != APFS_DECMPFS_TYPE_LZBITMAP_ATTR && type != APFS_DECMPFS_TYPE_LZBITMAP_RSRC) {
		return apfs_inflate_fast(d, src, src_len, dst, dst_len, out, fell_back);
	}
	if (src_len == 0) {
		return EIO;
	}
	if (src[0] == 'Z') {
		size_t n = 0;
		int r = zbm_decompress(dst, dst_len, src, src_len, &n);

		if (r < 0 || n > dst_len) {
			apfs_log("an LZBITMAP piece of %zu bytes for %zu: %d (%zu out)\n", src_len, dst_len, r, n);
			return EIO;
		}
		*out = n;
		return 0;
	}
	if ((src[0] & 0x0F) == 0x0F) {
		size_t n = src_len - 1 < dst_len ? src_len - 1 : dst_len;

		memcpy(dst, src + 1, n);
		*out = n;
		return 0;
	}
	apfs_log("an LZBITMAP piece of %zu bytes that starts with %02x\n", src_len, src[0]);
	return EIO;
}

static int
decmpfs_attr(struct apfs_nx *nx, uint32_t type, const uint8_t *src, size_t src_len, size_t want, uint8_t *dst, size_t *out)
{
	switch (type) {
	case APFS_DECMPFS_TYPE_RAW_ATTR: {
		const uint8_t *p = src;
		size_t n = src_len;

		if (n != want) {
			if (n == 0) {
				return EIO;
			}
			p++;
			n--;
		}
		if (n > want) {
			n = want;
		}
		memcpy(dst, p, n);
		*out = n;
		return 0;
	}
	case APFS_DECMPFS_TYPE_ZLIB_ATTR:
	case APFS_DECMPFS_TYPE_LZBITMAP_ATTR: {
		bool fb = false;
		int error = apfs_decode_piece(type, NULL, src, src_len, dst, want, out, &fb);

		if (fb && nx != NULL) {
			nx->inflate_fallbacks++;
		}
		return error;
	}
	default:
		return ENOTSUP;
	}
}

/*
 * A compressed file whose bytes are in the attribute: the whole thing is there, after the
 * header, with one marker byte in front when it was stored rather than compressed.  When
 * the context can hold it, it is produced once and kept.
 */
int
apfs_read_cfile_attr(struct apfs_vol *vol, const struct apfs_inode *ino,
    struct apfs_cfile *cf, uint64_t off, uint8_t *buf, size_t len, size_t *out)
{
	struct apfs_xattr xa;
	uint8_t *attr = NULL;
	uint8_t *plain = NULL;
	size_t attr_len = 0, plain_len = 0, alloc = 0;
	bool held = false;
	int error = 0;

	*out = 0;
	if (cf->held_cap != 0 && cf->held == 0) {
		plain = cf->held_data;          /* produced on an earlier call */
		plain_len = cf->held_len;
		held = true;
		goto copy;
	}

	error = apfs_xattr_lookup(vol, ino->obj_id, APFS_DECMPFS_XATTR_NAME, &xa);
	if (error) {
		return error;
	}
	alloc = APFS_XATTR_MAX_EMBEDDED_SIZE + 16;
	if (xa.flags & APFS_XATTR_DATA_STREAM) {
		if (xa.stream_size > 64u * 1024u * 1024u) {
			return EIO;
		}
		alloc = (size_t)xa.stream_size;
	}
	attr = apfs_alloc(alloc);
	if (attr == NULL) {
		return ENOMEM;
	}
	error = apfs_xattr_read(vol, ino->obj_id, APFS_DECMPFS_XATTR_NAME, attr, alloc, &attr_len);
	if (error) {
		goto out;
	}
	if (attr_len < 16) {
		error = EIO;
		goto out;
	}
	if (cf->size > 64u * 1024u * 1024u) {
		error = EIO;
		goto out;
	}
	if (cf->held_cap != 0 && cf->held_cap >= (size_t)cf->size) {
		plain = cf->held_data;
		held = true;
	} else {
		plain = apfs_alloc((size_t)cf->size ? (size_t)cf->size : 1);
		if (plain == NULL) {
			error = ENOMEM;
			goto out;
		}
	}
	error = decmpfs_attr(vol->nx, cf->type, attr + 16, attr_len - 16, (size_t)cf->size, plain, &plain_len);
	if (error) {
		goto out;
	}
	if (held) {
		cf->held = 0;
		cf->held_len = plain_len;
	}
copy:
	if (off < plain_len) {
		size_t n = plain_len - (size_t)off;

		if (n > len) {
			n = len;
		}
		memcpy(buf, plain + off, n);
		*out = n;
	}
out:
	if (attr != NULL) {
		apfs_free(attr, alloc);
	}
	if (plain != NULL && !held) {
		apfs_free(plain, (size_t)cf->size ? (size_t)cf->size : 1);
	}
	return error;
}

/*
 * A compressed file whose bytes are in com.apple.ResourceFork: the contents cut into
 * 64 KB pieces, each its own zlib stream.  The table saying where the pieces are was read
 * once by apfs_cfile_init(); the piece last decompressed is kept, so a reader working
 * through the file -- or a page fault asking for 16 KB of it -- does not decompress the
 * same 64 KB again.
 */
/*
 * What reading a compressed piece needs besides the file's own state: a decompressor, room
 * for the compressed bytes, and room for a piece when it goes to the file's cache.  Made
 * and thrown away on every read before, which was three allocations a read -- with the
 * lock held, and the 64 KB one big enough that the kernel goes to the VM for it.  They are
 * kept on the container now, taken and given back with the lock held, a few at most.
 */
#define APFS_PIECE_CAP    (APFS_DECMPFS_BLOCK_SIZE + 1024)   /* stored: 1 + 64 KB; zlib: a few bytes more */
#define APFS_SCRATCH_KEEP 16

#define APFS_BATCH   32
#define APFS_PAR_MAX 8
#define APFS_GROUP_CAP (1024 * 1024)

static void
scratch_free(struct apfs_scratch *sc)
{
	if (sc->dec != NULL) {
		libdeflate_free_decompressor(sc->dec);
	}
	if (sc->piece != NULL) {
		apfs_free(sc->piece, APFS_PIECE_CAP);
	}
	if (sc->mine != NULL) {
		apfs_free(sc->mine, APFS_DECMPFS_BLOCK_SIZE);
	}
	if (sc->raw != NULL) {
		apfs_free(sc->raw, sc->raw_cap);
	}
	if (sc->jobs != NULL) {
		apfs_free(sc->jobs, APFS_BATCH * sizeof(*sc->jobs));
	}
	if (sc->group != NULL) {
		apfs_free(sc->group, APFS_GROUP_CAP);
	}
	apfs_free(sc, sizeof(*sc));
}

struct apfs_scratch *
apfs_scratch_get(struct apfs_nx *nx)
{
	struct apfs_scratch *sc = nx->scratch;

	if (sc != NULL) {
		nx->scratch = sc->next;
		nx->scratch_kept--;
		sc->next = NULL;
		return sc;
	}
	sc = apfs_alloc(sizeof(*sc));
	if (sc == NULL) {
		return NULL;
	}
	sc->dec = libdeflate_alloc_decompressor();
	sc->piece = apfs_alloc(APFS_PIECE_CAP);
	sc->raw_cap = APFS_PIECE_CAP + 2 * (size_t)nx->block_size;
	sc->raw = apfs_alloc(sc->raw_cap);
	if (sc->dec == NULL || sc->piece == NULL || sc->raw == NULL) {
		scratch_free(sc);
		return NULL;
	}
	return sc;
}

void
apfs_scratch_put(struct apfs_nx *nx, struct apfs_scratch *sc)
{
	if (nx->scratch_kept >= APFS_SCRATCH_KEEP) {
		scratch_free(sc);
		return;
	}
	sc->next = nx->scratch;
	nx->scratch = sc;
	nx->scratch_kept++;
}

void
apfs_scratch_drain(struct apfs_nx *nx)
{
	while (nx->scratch != NULL) {
		struct apfs_scratch *sc = nx->scratch;

		nx->scratch = sc->next;
		scratch_free(sc);
	}
	nx->scratch_kept = 0;
}

/* One batch on its way: the jobs, a scratch for each worker, what each worker counted. */
struct apfs_batch {
	struct apfs_nx        *nx;
	struct apfs_piece_job *jobs;
	struct apfs_scratch   *sc[APFS_PAR_MAX];
	struct {
		uint64_t calls, bytes, data_ticks, inflate_ticks, out, fallbacks;
	} w[APFS_PAR_MAX];
};

static int
batch_one(void *arg, uint32_t item, uint32_t worker)
{
	struct apfs_batch *b = arg;
	struct apfs_piece_job *j = &b->jobs[item];
	struct apfs_scratch *sc = b->sc[worker];
	uint32_t bs = b->nx->block_size;
	size_t span = ((size_t)j->skew + j->plen + bs - 1) / bs * bs;
	size_t got = 0;
	bool fell_back = false;
	uint64_t t0, t1;
	int error;

	const uint8_t *src = j->src;

	t0 = apfs_ticks();
	if (src == NULL) {
		error = apfs_dev_read_data(b->nx, j->addr, sc->raw, span, &b->w[worker].calls, &b->w[worker].bytes);
		src = sc->raw + j->skew;
	} else {
		error = 0;
	}
	t1 = apfs_ticks();
	b->w[worker].data_ticks += t1 - t0;
	if (error) {
		j->error = error;
		return j->ra ? 0 : error;
	}
	error = apfs_decode_piece(j->type, sc->dec, src, j->plen, j->dst, j->want, &got, &fell_back);
	b->w[worker].inflate_ticks += apfs_ticks() - t1;
	b->w[worker].out += got;
	if (fell_back) {
		b->w[worker].fallbacks++;
	}
	if (error == 0 && got != j->want) {
		error = EIO;
	}
	j->error = error;
	return j->ra ? 0 : error;
}

/*
 * Pieces of a batch that lie one right after the other on the device -- the pieces of one
 * file, as a rule -- are read in one request, into sc->group, and the jobs decompress from
 * there.  From the phone's flash a request costs some 25 us besides the bytes (four of
 * 16 KB took 160 us, one of 64 KB 96), and a batch is up to 32 pieces.  A piece that has
 * no neighbour, or does not fit, is left to read itself.  Without the lock.
 */
static void
batch_group(struct apfs_nx *nx, struct apfs_scratch *sc, uint32_t n, uint64_t *calls, uint64_t *bytes, uint64_t *ticks)
{
	uint32_t bs = nx->block_size, k = 0;
	size_t used = 0;
	uint64_t t0 = apfs_ticks();

	for (k = 0; k < n; k++) {
		sc->jobs[k].src = NULL;
	}
	if (nx->cheap_requests) {
		return;                 /* each piece reads itself, on its own thread */
	}
	if (sc->group == NULL) {
		sc->group = apfs_alloc(APFS_GROUP_CAP);
		if (sc->group == NULL) {
			return;
		}
	}
	for (k = 0; k < n;) {
		uint64_t start = sc->jobs[k].addr * bs + sc->jobs[k].skew;
		uint64_t end = start + sc->jobs[k].plen, first_block = start / bs, span;
		uint32_t last = k;

		/* as far as the next piece starts where this one ends, and it all fits */
		while (last + 1 < n) {
			uint64_t s2 = sc->jobs[last + 1].addr * bs + sc->jobs[last + 1].skew;
			uint64_t e2 = s2 + sc->jobs[last + 1].plen;

			if (s2 != end || (e2 + bs - 1) / bs * bs - first_block * bs > APFS_GROUP_CAP - used) {
				break;
			}
			end = e2;
			last++;
		}
		span = (end + bs - 1) / bs * bs - first_block * bs;
		if (last > k && span <= APFS_GROUP_CAP - used &&
		    apfs_dev_read_data(nx, first_block, sc->group + used, (size_t)span, calls, bytes) == 0) {
			uint32_t m;

			for (m = k; m <= last; m++) {
				sc->jobs[m].src = sc->group + used +
				    (sc->jobs[m].addr * bs + sc->jobs[m].skew - first_block * bs);
			}
			used += (size_t)span;
		}
		k = last + 1;
	}
	*ticks += apfs_ticks() - t0;
}

/*
 * Do the `n` jobs gathered in sc->jobs: let go of the lock, spread them over the threads
 * nx->parallel brings (one scratch each, sc being the caller's), take the lock back and
 * add up what the workers counted.  Inflate time is then the sum over the workers.
 */
static int
batch_run(struct apfs_vol *vol, struct apfs_scratch *sc, uint32_t n)
{
	struct apfs_nx *nx = vol->nx;
	struct apfs_batch b;
	uint32_t workers = 1, w, i;
	uint64_t in = 0;
	int error = 0;

	memset(&b, 0, sizeof(b));
	b.nx = nx;
	b.jobs = sc->jobs;
	b.sc[0] = sc;
	if (nx->parallel != NULL && n > 1) {
		/* the threads shared out among the requests in flight: all of them to one alone */
		workers = nx->requests > 1 ? nx->parallel_max / nx->requests : nx->parallel_max;
		if (workers < 1) {
			workers = 1;
		}
		if (workers > n) {
			workers = n;
		}
		if (workers > APFS_PAR_MAX) {
			workers = APFS_PAR_MAX;
		}
		for (w = 1; w < workers; w++) {
			b.sc[w] = apfs_scratch_get(nx);
			if (b.sc[w] == NULL) {
				break;
			}
		}
		workers = w;
	}
	nx_unlock(nx);
	batch_group(nx, sc, n, &b.w[0].calls, &b.w[0].bytes, &b.w[0].data_ticks);
	if (workers > 1) {
		error = nx->parallel(nx->parallel_ctx, n, workers, batch_one, &b);
	} else {
		for (i = 0; i < n; i++) {
			int e = batch_one(&b, i, 0);

			if (e != 0 && error == 0) {
				error = e;
			}
		}
	}
	nx_relock(nx);
	for (i = 0; i < n; i++) {
		in += sc->jobs[i].plen;
	}
	for (w = 0; w < workers; w++) {
		nx->data_calls += b.w[w].calls;
		nx->data_bytes += b.w[w].bytes;
		nx->data_ticks += b.w[w].data_ticks;
		nx->inflate_ticks += b.w[w].inflate_ticks;
		nx->inflate_out += b.w[w].out;
		nx->inflate_fallbacks += b.w[w].fallbacks;
		if (w > 0) {
			apfs_scratch_put(nx, b.sc[w]);
		}
	}
	nx->inflate_calls += n;
	nx->inflate_in += in;
	nx->batch_calls++;
	nx->batch_pieces += n;
	return error;
}

int
apfs_read_cfile_rsrc(struct apfs_vol *vol, const struct apfs_inode *ino,
    struct apfs_cfile *cf, uint64_t off, uint8_t *buf, size_t len, size_t *out)
{
	struct apfs_scratch *sc = NULL;
	uint8_t *big = NULL;            /* a piece bigger than APFS_PIECE_CAP, should there be one */
	size_t big_cap = 0;
	uint32_t bs = vol->nx->block_size;
	uint32_t nbatch = 0;            /* whole pieces gathered in sc->jobs, not yet done */
	uint32_t ra_at = 0, nra = 0;    /* read-ahead jobs: sc->jobs[ra_at .. ra_at + nra) */
	uint64_t first, last, i;
	int error = 0;

	*out = 0;
	(void)ino;
	if (cf->piece_count == 0 || cf->piece_off == NULL) {
		return EIO;
	}
	if (off >= cf->size) {
		return 0;
	}
	if (len > cf->size - off) {
		len = (size_t)(cf->size - off);
	}
	first = off / APFS_DECMPFS_BLOCK_SIZE;
	last = (off + len - 1) / APFS_DECMPFS_BLOCK_SIZE;
	if (last >= cf->piece_count) {
		return EIO;
	}

	for (i = first; i <= last; i++) {
		size_t want = APFS_DECMPFS_BLOCK_SIZE;
		size_t from_in_piece, n, got = 0;

		if ((i + 1) * APFS_DECMPFS_BLOCK_SIZE > cf->size) {
			want = (size_t)(cf->size - i * APFS_DECMPFS_BLOCK_SIZE);
		}
		from_in_piece = (off > i * APFS_DECMPFS_BLOCK_SIZE)
		    ? (size_t)(off - i * APFS_DECMPFS_BLOCK_SIZE) : 0;
		if (cf->held != i && cf->ra_count > 0 && !cf->ra_filling &&
		    i >= cf->ra_first && i - cf->ra_first < cf->ra_count && cf->ra_len[i - cf->ra_first] == want) {
			/* read ahead by an earlier request of this reader's */
			n = want - from_in_piece;
			if (n > len - *out) {
				n = len - *out;
			}
			memcpy(buf + *out, cf->ra_data +
			    (size_t)(i - cf->ra_first) * APFS_DECMPFS_BLOCK_SIZE + from_in_piece, n);
			*out += n;
			vol->nx->ra_hits++;
			continue;
		}
		if (cf->held != i) {
			uint32_t plen = cf->piece_len[i];
			uint64_t poff = cf->table_base + cf->piece_off[i];
			bool raw_type = (cf->type == APFS_DECMPFS_TYPE_RAW_RSRC);
			struct apfs_run runs[APFS_MAX_RUNS];
			uint32_t nruns = 0;
			uint64_t covered = 0, calls = 0, bytes = 0, t0, t1, t2;
			bool planned = false, fell_back = false;
			/*
			 * The whole piece wanted, from its start (a 64 KB read at a 64 KB
			 * offset, which is what read(2) in big chunks and pagein ask for):
			 * straight into the caller's buffer, and the file's cache is left as
			 * it was.  Otherwise into a buffer of our own, which goes into the
			 * file's cache once the lock is back, by swapping buffers.
			 */
			bool direct = !raw_type && from_in_piece == 0 && len - *out >= want;
			const uint8_t *src;
			uint8_t *piece, *dst = NULL;
			size_t got_len = 0;

			if (sc == NULL) {
				sc = apfs_scratch_get(vol->nx);
				if (sc == NULL) {
					error = ENOMEM;
					goto out;
				}
			}
			piece = sc->piece;
			if (plen <= APFS_PIECE_CAP && poff < cf->rsrc_size && plen <= cf->rsrc_size - poff) {
				error = apfs_stream_plan(vol, cf->rsrc_id, poff, plen, runs, APFS_MAX_RUNS, &nruns, &covered);
				if (error) {
					goto out;
				}
				planned = (covered == plen);
			}
			if (!planned) {
				/*
				 * Bigger than a piece should be, running past the fork's end, or
				 * in more runs than a plan holds: the old way, with the lock.
				 */
				if (plen > APFS_PIECE_CAP) {
					if (plen > big_cap) {
						if (big != NULL) {
							apfs_free(big, big_cap);
						}
						big_cap = plen;
						big = apfs_alloc(big_cap);
						if (big == NULL) {
							error = ENOMEM;
							goto out;
						}
					}
					piece = big;
				}
				error = apfs_read_stream(vol, cf->rsrc_id, cf->rsrc_size, poff, piece, plen, &got);
				if (error) {
					goto out;
				}
				if (got < plen) {
					error = EIO;
					goto out;
				}
			}
			if (direct && planned && nruns == 1 && runs[0].at == 0 && runs[0].len == plen) {
				/* its place in the caller's buffer is kept; batch_run fills it */
				struct apfs_piece_job *j;

				if (sc->jobs == NULL) {
					sc->jobs = apfs_alloc(APFS_BATCH * sizeof(*sc->jobs));
					if (sc->jobs == NULL) {
						error = ENOMEM;
						goto out;
					}
				}
				j = &sc->jobs[nbatch++];
				j->addr = runs[0].addr;
				j->skew = runs[0].skew;
				j->plen = plen;
				j->dst = buf + *out;
				j->want = want;
				j->ra = false;
				j->type = cf->type;
				*out += want;
				if (nbatch == APFS_BATCH) {
					error = batch_run(vol, sc, nbatch);
					nbatch = 0;
					if (error) {
						goto out;
					}
				}
				/*
				 * The last piece of this request, the one right after where this
				 * reader's last request ended, and threads to spare for it (the
				 * share batch_run would give it is two or more): the pieces after it
				 * go into this batch as well, into ra_data.
				 */
				if (i == last && i >= 1 && i == cf->ra_expect && !cf->ra_filling &&
				    vol->nx->parallel != NULL && i + 1 < cf->piece_count &&
				    vol->nx->parallel_max / (vol->nx->requests > 1 ? vol->nx->requests : 1) >= 2) {
					uint64_t k;

					/*
					 * Claimed before the pieces are planned: planning reads the tree,
					 * which can let go of the lock, and nobody else may fill ra_data.
					 */
					cf->ra_filling = true;
					if (cf->ra_data == NULL) {
						cf->ra_data = apfs_alloc((size_t)APFS_RA_PIECES *
						    APFS_DECMPFS_BLOCK_SIZE);
					}
					cf->ra_count = 0;
					ra_at = nbatch;
					for (k = i + 1; cf->ra_data != NULL && k < cf->piece_count &&
					    k - i <= APFS_RA_PIECES && nbatch < APFS_BATCH; k++) {
						size_t kwant = APFS_DECMPFS_BLOCK_SIZE;
						uint32_t kplen = cf->piece_len[k];
						uint64_t kpoff = cf->table_base + cf->piece_off[k];
						struct apfs_run kruns[APFS_MAX_RUNS];
						uint32_t knruns = 0;
						uint64_t kcovered = 0;

						if ((k + 1) * APFS_DECMPFS_BLOCK_SIZE > cf->size) {
							kwant = (size_t)(cf->size - k * APFS_DECMPFS_BLOCK_SIZE);
						}
						if (kplen > APFS_PIECE_CAP || kpoff >= cf->rsrc_size || kplen > cf->rsrc_size - kpoff ||
						    apfs_stream_plan(vol, cf->rsrc_id, kpoff, kplen, kruns,
						    APFS_MAX_RUNS, &knruns, &kcovered) != 0 ||
						    kcovered != kplen || knruns != 1 || kruns[0].at != 0 || kruns[0].len != kplen) {
							break;  /* not one for a batch: the read-ahead stops here */
						}
						j = &sc->jobs[nbatch++];
						j->addr = kruns[0].addr;
						j->skew = kruns[0].skew;
						j->plen = kplen;
						j->dst = cf->ra_data + (size_t)(k - i - 1) * APFS_DECMPFS_BLOCK_SIZE;
						j->want = kwant;
						j->ra = true;
						j->type = cf->type;
						cf->ra_len[k - i - 1] = (uint32_t)kwant;
						nra++;
					}
					if (nra > 0) {
						cf->ra_first = i + 1;
					} else {
						cf->ra_filling = false;
					}
				}
				continue;
			}
			if (!raw_type && !direct && sc->mine == NULL) {
				sc->mine = apfs_alloc(APFS_DECMPFS_BLOCK_SIZE);
				if (sc->mine == NULL) {
					error = ENOMEM;
					goto out;
				}
			}
			dst = direct ? buf + *out : sc->mine;

			/*
			 * Without the lock from here: reading the piece off the device and
			 * decompressing it touch nothing anyone else can see.  Decompressing
			 * is most of the time spent here -- with the lock held through it,
			 * four readers on eight processors kept the lock busy 94% of the
			 * time.  Two readers of the same file may decompress the same piece
			 * once each; that is the price, and the cache stays right either way.
			 */
			t0 = apfs_ticks();
			nx_unlock(vol->nx);
			src = piece;
			if (planned && nruns == 1 && runs[0].at == 0 && runs[0].len == plen) {
				/* the usual case: the blocks the piece lies in, in one request */
				size_t span = ((size_t)runs[0].skew + plen + bs - 1) / bs * bs;

				error = apfs_dev_read_data(vol->nx, runs[0].addr, sc->raw, span, &calls, &bytes);
				src = sc->raw + runs[0].skew;
			} else if (planned) {
				error = apfs_stream_fetch(vol->nx, runs, nruns, covered, piece, sc->raw, &calls, &bytes);
			}
			t1 = apfs_ticks();
			if (error == 0 && !raw_type) {
				error = apfs_decode_piece(cf->type, sc->dec, src, plen, dst, want, &got_len, &fell_back);
			}
			nx_relock(vol->nx);
			t2 = apfs_ticks();
			vol->nx->data_calls += calls;
			vol->nx->data_bytes += bytes;
			vol->nx->data_ticks += t1 - t0;
			if (!raw_type) {
				if (fell_back) {
					vol->nx->inflate_fallbacks++;
				}
				vol->nx->inflate_ticks += t2 - t1;
				vol->nx->inflate_calls++;
				vol->nx->inflate_in += plen;
				vol->nx->inflate_out += got_len;
			}
			if (error) {
				goto out;
			}
			if (raw_type) {
				size_t m = plen < want ? (size_t)plen : want;

				cf->held = APFS_NO_PIECE;
				memcpy(cf->held_data, src, m);
				cf->held_len = m;
			} else {
				if (got_len != want) {
					error = EIO;
					goto out;
				}
				if (direct) {
					*out += want;
					continue;
				}
				/* in it goes: the old piece's buffer becomes ours */
				{
					uint8_t *t = cf->held_data;

					cf->held_data = sc->mine;
					sc->mine = t;
				}
				cf->held_len = got_len;
			}
			if (cf->held_len != want) {
				error = EIO;
				goto out;
			}
			cf->held = i;
		}
		n = cf->held_len - from_in_piece;
		if (n > len - *out) {
			n = len - *out;
		}
		memcpy(buf + *out, cf->held_data + from_in_piece, n);
		*out += n;
	}
	if (nbatch > 0) {
		error = batch_run(vol, sc, nbatch);
	}
	if (nra > 0) {
		uint32_t k;

		cf->ra_count = nra;
		for (k = 0; k < nra; k++) {
			if (sc->jobs[ra_at + k].error != 0) {
				cf->ra_count = k;       /* what came before the first that failed */
				break;
			}
		}
		vol->nx->ra_batches++;
		vol->nx->ra_pieces += cf->ra_count;
		cf->ra_filling = false;
		nra = 0;
	}
	if (error == 0) {
		cf->ra_expect = ((off + len) % APFS_DECMPFS_BLOCK_SIZE == 0)
		    ? (off + len) / APFS_DECMPFS_BLOCK_SIZE : APFS_NO_PIECE;
	}
out:
	if (nra > 0) {
		/* given up on before the batch ran: nothing in ra_data is good */
		cf->ra_count = 0;
		cf->ra_filling = false;
	}
	if (big != NULL) {
		apfs_free(big, big_cap);
	}
	if (sc != NULL) {
		apfs_scratch_put(vol->nx, sc);
	}
	return error;
}
